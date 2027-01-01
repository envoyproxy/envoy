#include "test/common/listener_manager/listener_manager_impl_test.h"

#include <cerrno>
#include <chrono>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "envoy/admin/v3/config_dump.pb.h"
#include "envoy/config/core/v3/address.pb.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/core/v3/config_source.pb.h"
#include "envoy/config/listener/v3/listener.pb.h"
#include "envoy/server/filter_config.h"
#include "envoy/server/listener_manager.h"
#include "envoy/stream_info/filter_state.h"

#include "source/common/api/os_sys_calls_impl.h"
#ifdef __linux__
#include "source/common/api/os_sys_calls_impl_linux.h"
#endif
#include "source/common/common/base64.h"
#include "source/common/common/cpu_affinity.h"
#include "source/common/common/hash.h"
#include "source/common/config/metadata.h"
#include "source/common/init/manager_impl.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/connection_balancer_impl.h"
#include "source/common/network/io_socket_handle_impl.h"
#include "source/common/network/reuse_port_bpf_cpu_steering_option_impl.h"
#include "source/common/network/socket_interface_impl.h"
#include "source/common/network/utility.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/protobuf/utility.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/tls/ssl_socket.h"
#include "source/extensions/common/matcher/ip_range_matcher.h"
#include "source/extensions/filters/listener/original_dst/original_dst.h"
#include "source/extensions/filters/listener/tls_inspector/tls_inspector.h"

#include "test/common/listener_manager/config.pb.h"
#include "test/common/listener_manager/config.pb.validate.h"
#include "test/mocks/config/mocks.h"
#include "test/mocks/init/mocks.h"
#include "test/mocks/matcher/mocks.h"
#include "test/mocks/server/listener_update_callbacks.h"
#include "test/server/utility.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/registry.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/threadsafe_singleton_injector.h"
#include "test/test_common/utility.h"

#include "absl/strings/escaping.h"
#include "absl/strings/match.h"

namespace Envoy {
namespace Server {
namespace {

using ::Envoy::StatusHelpers::HasStatusMessage;
using ::Envoy::StatusHelpers::IsOk;
using ::Envoy::StatusHelpers::IsOkAndHolds;
using testing::ByMove;
using testing::ElementsAre;
using testing::Eq;
using testing::HasSubstr;
using testing::InSequence;
using testing::IsEmpty;
using ::testing::Not;
using testing::Optional;
using testing::Pointee;
using testing::Property;
using testing::Ref;
using testing::Return;
using testing::ReturnRef;
using testing::ReturnRefOfCopy;
using testing::SaveArg;
using testing::Sequence;
using testing::Throw;

// For internal listener test only.
SINGLETON_MANAGER_REGISTRATION(internal_listener_registry);

// A drain of filter chains with a long drain time creates an idle check timer after its drain
// timer, unless the release_idle_draining_filter_chains runtime guard is disabled.
void expectIdleCheckTimer(Event::MockDispatcher& dispatcher) {
  if (Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.release_idle_draining_filter_chains")) {
    new NiceMock<Event::MockTimer>(&dispatcher);
  }
}

class ListenerManagerImplWithDispatcherStatsTest : public ListenerManagerImplTest {
protected:
  ListenerManagerImplWithDispatcherStatsTest() { enable_dispatcher_stats_ = true; }
};

class ListenerManagerImplWithRealFiltersTest : public ListenerManagerImplTest {
public:
  void SetUp() override {
    ListenerManagerImplTest::SetUp();
    ASSERT_NE(nullptr, server_.singletonManager().getTyped<Network::InternalListenerRegistry>(
                           "internal_listener_registry_singleton",
                           [registry = internal_registry_]() { return registry; }));
  }

  /**
   * Create an IPv4 listener with a given name.
   */
  envoy::config::listener::v3::Listener createIPv4Listener(const std::string& name) {
    envoy::config::listener::v3::Listener listener = parseListenerFromV3Yaml(R"EOF(
      address:
        socket_address: { address: 127.0.0.1, port_value: 1111 }
      filter_chains:
      - filters: []
        name: foo
    )EOF");
    listener.set_name(name);
    return listener;
  }

  /**
   * Used by some tests below to validate that, if a given socket option is valid on this platform
   * and set in the Listener, it should result in a call to setsockopt() with the appropriate
   * values.
   */
  void testSocketOption(const envoy::config::listener::v3::Listener& listener,
                        const envoy::config::core::v3::SocketOption::SocketState& expected_state,
                        const Network::SocketOptionName& expected_option, int expected_value,
                        uint32_t expected_num_options = 1,
                        ListenerComponentFactory::BindType bind_type =
                            ListenerComponentFactory::BindType::NoReusePort) {
    if (expected_option.hasValue()) {
      expectCreateListenSocket(expected_state, expected_num_options, bind_type);
      expectSetsockopt(expected_option.level(), expected_option.option(), expected_value,
                       expected_num_options);
      addOrUpdateListener(listener);
      EXPECT_EQ(1U, manager_->listeners().size());
    } else {
      EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(listener), EnvoyException,
                                "MockListenerComponentFactory: Setting socket options failed");
      EXPECT_EQ(0U, manager_->listeners().size());
    }
  }
};

// The real filter tests build filter chains and listener config, which
// `envoy.restart_features.defer_worker_routing_init` does not affect, so they run with the
// flag at its default. Tests that depend on what the flag changes, UDP listener worker routing
// or when a listener registers its init target (eg warming), use this suite to run with both
// values.
class ListenerManagerImplWithRealFiltersWorkerRoutingTest
    : public ListenerManagerImplWithRealFiltersTest {};

class ListenerManagerImplForInPlaceFilterChainUpdateTest : public Event::SimulatedTimeSystem,
                                                           public ListenerManagerImplTest {
public:
  envoy::config::listener::v3::Listener createDefaultListener() {
    envoy::config::listener::v3::Listener listener_proto;
    std::ignore = Protobuf::TextFormat::ParseFromString(R"EOF(
    name: "foo"
    address: {
      socket_address: {
        address: "127.0.0.1"
        port_value: 1234
      }
    }
    filter_chains: {}
  )EOF",
                                                        &listener_proto);
    return listener_proto;
  }

  void expectAddListener(const envoy::config::listener::v3::Listener& listener_proto,
                         ListenerHandle*) {
    EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
    EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
    addOrUpdateListener(listener_proto);
    worker_->callAddCompletion();
    EXPECT_EQ(1UL, manager_->listeners().size());
    checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);
  }

  // Performs an in-place filter chain update against a gradual, 600s server drain and returns
  // the drain event the workers were notified with, so that the strategy the filter chain drain
  // picked is observable.
  Network::ConnectionDrainEvent inPlaceUpdateAndCaptureDrainEvent();

  Network::MockListenSocket*
  expectUpdateToThenDrain(const envoy::config::listener::v3::Listener& new_listener_proto,
                          ListenerHandle* old_listener_handle,
                          OptRef<Network::MockListenSocket> socket,
                          ListenerComponentFactory::BindType bind_type = default_bind_type) {
    Network::MockListenSocket* new_socket;
    if (socket.has_value()) {
      new_socket = new NiceMock<Network::MockListenSocket>();
      EXPECT_CALL(socket.value().get(), duplicate())
          .WillOnce(Return(ByMove(std::unique_ptr<Network::Socket>(new_socket))));
    } else {
      new_socket = listener_factory_.socket_.get();
      EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, bind_type, _, 0));
    }
    EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
    EXPECT_CALL(*worker_, stopListener(_, _, _));
    EXPECT_CALL(*old_listener_handle->drain_manager_,
                startDrainSequence(Network::DrainDirection::All, _));

    EXPECT_TRUE(addOrUpdateListener(new_listener_proto));

    EXPECT_CALL(*worker_, removeListener(_, _));
    old_listener_handle->drain_manager_->drain_sequence_completion_();

    EXPECT_CALL(*old_listener_handle, onDestroy());
    worker_->callRemovalCompletion();
    return new_socket;
  }

  void expectRemove(const envoy::config::listener::v3::Listener& listener_proto,
                    ListenerHandle* listener_handle, Network::MockListenSocket& socket) {

    EXPECT_CALL(*worker_, stopListener(_, _, _));
    EXPECT_CALL(socket, close());
    EXPECT_CALL(*listener_handle->drain_manager_,
                startDrainSequence(Network::DrainDirection::All, _));
    EXPECT_TRUE(manager_->removeListener(listener_proto.name()));

    EXPECT_CALL(*worker_, removeListener(_, _));
    listener_handle->drain_manager_->drain_sequence_completion_();

    EXPECT_CALL(*listener_handle, onDestroy());
    worker_->callRemovalCompletion();
  }
};

class MockLdsApi : public LdsApi {
public:
  MOCK_METHOD(std::string, versionInfo, (), (const));
};

TEST_P(ListenerManagerImplWithRealFiltersTest, EmptyFilter) {
  const std::string yaml = R"EOF(
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  name: foo
  )EOF";

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(&manager_->httpContext(), &server_.httpContext());
  EXPECT_EQ(1U, manager_->listeners().size());
  EXPECT_EQ(std::chrono::milliseconds(15000),
            manager_->listeners().front().get().listenerFiltersTimeout());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, DefaultListenerPerConnectionBufferLimit) {
  const std::string yaml = R"EOF(
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  name: foo
  )EOF";

  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1024 * 1024U, manager_->listeners().back().get().perConnectionBufferLimitBytes());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, DuplicatePortNotAllowed) {
  const std::string yaml1 = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  name: foo
  )EOF";

  const std::string yaml2 = R"EOF(
name: bar
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  name: foo
  )EOF";

  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml1));
  EXPECT_THROW_WITH_MESSAGE(
      addOrUpdateListener(parseListenerFromV3Yaml(yaml2)), EnvoyException,
      "error adding listener: 'bar' has duplicate address '127.0.0.1:1234' as existing listener, "
      "to check if the listener has duplicated addresses with other listeners or "
      "'enable_reuse_port' is set to 'false' for the listener");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, DuplicateNonIPAddressNotAllowed) {
  const std::string yaml1 = R"EOF(
name: foo
address:
  pipe:
    path: /path
filter_chains:
- filters: []
  name: foo
  )EOF";

  const std::string yaml2 = R"EOF(
name: bar
address:
  pipe:
    path: /path
filter_chains:
- filters: []
  name: foo
  )EOF";

  addOrUpdateListener(parseListenerFromV3Yaml(yaml1));
  EXPECT_THROW_WITH_MESSAGE(
      addOrUpdateListener(parseListenerFromV3Yaml(yaml2)), EnvoyException,
      "error adding listener: 'bar' has duplicate address '/path' as existing listener, to check "
      "if the listener has duplicated addresses with other listeners or 'enable_reuse_port' is set "
      "to 'false' for the listener");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, MultipleAddressesDuplicatePortNotAllowed) {
  const std::string yaml1 = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.1
      port_value: 1234
filter_chains:
- filters: []
  name: foo
  )EOF";

  const std::string yaml2 = R"EOF(
name: bar
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.3
      port_value: 1234
filter_chains:
- filters: []
  name: foo
  )EOF";

  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0)).Times(2);
  addOrUpdateListener(parseListenerFromV3Yaml(yaml1));
  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml2)), EnvoyException,
                            "error adding listener: 'bar' has duplicate address "
                            "'127.0.0.1:1234,127.0.0.3:1234' as existing listener, to check if the "
                            "listener has duplicated addresses with other listeners or "
                            "'enable_reuse_port' is set to 'false' for the listener");
}

TEST_P(ListenerManagerImplWithRealFiltersTest,
       MultipleAddressesDuplicatePortNotAllowedWithZeroPortAndNonBind) {
  const std::string yaml1 = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 0
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.2
      port_value: 0
bind_to_port: false
filter_chains:
- filters: []
  name: foo
  )EOF";

  const std::string yaml2 = R"EOF(
name: bar
address:
  socket_address:
    address: 127.0.0.1
    port_value: 0
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.3
      port_value: 0
bind_to_port: false
filter_chains:
- filters: []
  name: foo
  )EOF";

  addOrUpdateListener(parseListenerFromV3Yaml(yaml1));
  EXPECT_THROW_WITH_MESSAGE(
      addOrUpdateListener(parseListenerFromV3Yaml(yaml2)), EnvoyException,
      "error adding listener: 'bar' has duplicate address "
      "'127.0.0.1:0,127.0.0.3:0' as existing listener, to check if the listener has duplicated "
      "addresses with other listeners or 'enable_reuse_port' is set to 'false' for the listener");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, AllowCreateListenerWithMutipleZeroPorts) {
  const std::string yaml1 = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 0
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.2
      port_value: 0
filter_chains:
- filters: []
  name: foo
  )EOF";

  const std::string yaml2 = R"EOF(
name: bar
address:
  socket_address:
    address: 127.0.0.1
    port_value: 0
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.2
      port_value: 0
filter_chains:
- filters: []
  name: foo
  )EOF";

  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0)).Times(2);
  addOrUpdateListener(parseListenerFromV3Yaml(yaml1));
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0)).Times(2);
  addOrUpdateListener(parseListenerFromV3Yaml(yaml2));
}

TEST_P(ListenerManagerImplWithRealFiltersTest, AllowAddressesUpdatePartially) {
  // Update one of the addresses from '127.0.0.2:1000' to '127.0.0.3:2000'.
  const std::string yaml1 = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1000
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.2
      port_value: 1000
filter_chains:
- filters: []
  name: foo
  )EOF";

  const std::string yaml2 = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1000
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.3
      port_value: 2000
filter_chains:
- filters: []
  name: foo
  )EOF";

  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0)).Times(2);
  addOrUpdateListener(parseListenerFromV3Yaml(yaml1));
#ifdef __linux__
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0)).Times(2);
  addOrUpdateListener(parseListenerFromV3Yaml(yaml2));
#else
  // Without reuse port, the new version of the listener cannot bind '127.0.0.1:1000' while the
  // existing version holds it.
  EXPECT_THROW_WITH_REGEX(addOrUpdateListener(parseListenerFromV3Yaml(yaml2)), EnvoyException,
                          "'foo' has duplicate address");
#endif
}

TEST_P(ListenerManagerImplWithRealFiltersTest,
       AllowUpdateSocketOptionsIfNotDuplicatedEvenReusePortIsDisabled) {
  // All addresses are different, so it should be allowed to update socket options even
  // reuse port is disabled.
  const std::string yaml1 = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1000
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.2
      port_value: 1000
enable_reuse_port: false
filter_chains:
- filters: []
  name: foo
  )EOF";

  const std::string yaml2 = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.4
    port_value: 1000
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.3
      port_value: 2000
enable_reuse_port: false
socket_options:
    - level: 1
      name: 9
      int_value: 1
filter_chains:
- filters: []
  name: foo
  )EOF";

  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::NoReusePort, _, 0))
      .Times(2);
  addOrUpdateListener(parseListenerFromV3Yaml(yaml1));
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::NoReusePort, _, 0))
      .Times(2);
  addOrUpdateListener(parseListenerFromV3Yaml(yaml2));
}

TEST_P(ListenerManagerImplWithRealFiltersTest, SetListenerPerConnectionBufferLimit) {
  const std::string yaml = R"EOF(
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  name: foo
per_connection_buffer_limit_bytes: 8192
  )EOF";

  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(8192U, manager_->listeners().back().get().perConnectionBufferLimitBytes());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, BufferHighWatermarkTimeoutConfigured) {
  const std::string yaml = R"EOF(
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  name: foo
  )EOF";

  auto config = parseListenerFromV3Yaml(yaml);
  config.mutable_per_connection_buffer_high_watermark_timeout()->set_seconds(5);

  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(config);
  EXPECT_EQ(std::chrono::seconds(5),
            manager_->listeners().back().get().perConnectionBufferHighWatermarkTimeout());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, ZeroBufferHighWatermarkTimeout) {
  const std::string yaml = R"EOF(
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  name: foo
  )EOF";

  auto config = parseListenerFromV3Yaml(yaml);
  config.mutable_per_connection_buffer_high_watermark_timeout()->set_seconds(0);

  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(config);
  EXPECT_EQ(std::chrono::milliseconds(0),
            manager_->listeners().back().get().perConnectionBufferHighWatermarkTimeout());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, TlsTransportSocket) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  name: foo
  transport_socket:
    name: tls
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
      common_tls_context:
        tls_certificates:
        - certificate_chain:
            filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
          private_key:
            filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
        validation_context:
          trusted_ca:
            filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
          match_subject_alt_names:
            exact: localhost
            exact: 127.0.0.1
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "8.8.8.8", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, TransportSocketConnectTimeout) {
  const std::string yaml = R"EOF(
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  name: foo
  transport_socket_connect_timeout: 3s
  )EOF";

  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "", {}, "8.8.8.8", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_EQ(filter_chain->transportSocketConnectTimeout(), std::chrono::seconds(3));
}

TEST_P(ListenerManagerImplWithRealFiltersTest, FilterChainNameAndMetadata) {
  const std::string yaml = R"EOF(
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- name: foo
  metadata:
    filter_metadata:
      envoy.test:
        test_key: "test_value"
  filters: []
  )EOF";

  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "", {}, "8.8.8.8", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_EQ(filter_chain->name(), "foo");
  const auto& filter_chain_info = filter_chain->filterChainInfo();
  EXPECT_EQ(
      Config::Metadata::metadataValue(&filter_chain_info->metadata(), "envoy.test", "test_key")
          .string_value(),
      "test_value");
}

TEST_P(ListenerManagerImplWithRealFiltersWorkerRoutingTest, UdpGroDisabledByDefault) {
  if (!ENVOY_SOCKET_UDP_GRO.hasValue()) {
    GTEST_SKIP();
  }
  ON_CALL(os_sys_calls_, supportsUdpGro()).WillByDefault(Return(true));
  const auto listener = parseListenerFromV3Yaml(R"EOF(
name: udp
address:
  socket_address: { protocol: UDP, address: 127.0.0.1, port_value: 0 }
)EOF");
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, Network::Socket::Type::Datagram, _,
                                 ListenerComponentFactory::BindType::ReusePort, _, 0));
  EXPECT_CALL(*listener_factory_.socket_, setSocketOption(_, _, _, _))
      .WillRepeatedly(Return(Api::SysCallIntResult{0, 0}));
  expectSetsockopt(ENVOY_SOCKET_UDP_GRO.level(), ENVOY_SOCKET_UDP_GRO.option(), 0);

  EXPECT_TRUE(addOrUpdateListener(listener));
  EXPECT_EQ(1U, manager_->listeners().size());
}

TEST_P(ListenerManagerImplWithRealFiltersWorkerRoutingTest, UdpGroDisabledOnUpdate) {
  if (!ENVOY_SOCKET_UDP_GRO.hasValue()) {
    GTEST_SKIP();
  }
  ON_CALL(os_sys_calls_, supportsUdpGro()).WillByDefault(Return(true));
  auto listener = parseListenerFromV3Yaml(R"EOF(
name: udp
address:
  socket_address: { protocol: UDP, address: 127.0.0.1, port_value: 0 }
udp_listener_config:
  downstream_socket_config:
    prefer_gro: true
)EOF");
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, Network::Socket::Type::Datagram, _,
                                 ListenerComponentFactory::BindType::ReusePort, _, 0));
  EXPECT_CALL(*listener_factory_.socket_, setSocketOption(_, _, _, _))
      .WillRepeatedly(Return(Api::SysCallIntResult{0, 0}));
  expectSetsockopt(ENVOY_SOCKET_UDP_GRO.level(), ENVOY_SOCKET_UDP_GRO.option(), 1);
  EXPECT_TRUE(addOrUpdateListener(listener));

  // Reusing the old socket would leave GRO enabled with a reader that cannot split aggregates.
  listener.mutable_udp_listener_config()
      ->mutable_downstream_socket_config()
      ->mutable_prefer_gro()
      ->set_value(false);
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, Network::Socket::Type::Datagram, _,
                                 ListenerComponentFactory::BindType::ReusePort, _, 0));
  expectSetsockopt(ENVOY_SOCKET_UDP_GRO.level(), ENVOY_SOCKET_UDP_GRO.option(), 0);

  EXPECT_TRUE(addOrUpdateListener(listener));
  EXPECT_EQ(1U, manager_->listeners().size());
}

TEST_P(ListenerManagerImplWithRealFiltersWorkerRoutingTest, UdpAddress) {
  EXPECT_CALL(*worker_, start(_, _, _));
  EXPECT_FALSE(manager_->isWorkerStarted());
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
  // Validate that there are no active listeners and workers are started.
  EXPECT_EQ(0, server_.stats_store_
                   .gauge("listener_manager.total_active_listeners",
                          Stats::Gauge::ImportMode::NeverImport)
                   .value());
  EXPECT_EQ(1, server_.stats_store_
                   .gauge("listener_manager.workers_started", Stats::Gauge::ImportMode::NeverImport)
                   .value());

  const std::string proto_text = R"EOF(
    address: {
      socket_address: {
        protocol: UDP
        address: "127.0.0.1"
        port_value: 1234
      }
    }
  )EOF";
  envoy::config::listener::v3::Listener listener_proto;
  EXPECT_TRUE(Protobuf::TextFormat::ParseFromString(proto_text, &listener_proto));

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, Network::Socket::Type::Datagram, _,
                                 ListenerComponentFactory::BindType::ReusePort, _, 0))
      .WillOnce([this](const Network::Address::InstanceConstSharedPtr&, Network::Socket::Type,
                       const Network::Socket::OptionsSharedPtr&, ListenerComponentFactory::BindType,
                       const Network::SocketCreationOptions&,
                       uint32_t) { return listener_factory_.socket_; });
  EXPECT_CALL(*listener_factory_.socket_, setSocketOption(_, _, _, _)).Times(testing::AtLeast(1));
  EXPECT_CALL(os_sys_calls_, close(_)).WillRepeatedly(Return(Api::SysCallIntResult{0, errno}));
  addOrUpdateListener(listener_proto);
  EXPECT_EQ(1u, manager_->listeners().size());

  // Stopping listeners must not close connectionless UDP listen sockets, so a hot restart
  // parent can keep reading from them during drain.
  EXPECT_CALL(*worker_, stopListener(_, _, _))
      .WillOnce([](Network::ListenerConfig&, const Network::ExtraShutdownListenerOptions&,
                   std::function<void()> completion) { completion(); });
  EXPECT_CALL(server_.dispatcher_, post(_)).WillOnce([](Event::PostCb callback) { callback(); });
  EXPECT_CALL(*listener_factory_.socket_, close()).Times(0u);
  manager_->stopListeners(ListenerManager::StopListenersType::All, {});
  EXPECT_TRUE(listener_factory_.socket_->socket_is_open_);
}

TEST_P(ListenerManagerImplWithRealFiltersTest, AllowOnlyDefaultFilterChain) {
  const std::string yaml = R"EOF(
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
default_filter_chain:
  filters: []
  )EOF";

  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1, manager_->listeners().size());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, BadListenerConfig) {
  const std::string yaml = R"EOF(
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
test: a
  )EOF";

  EXPECT_THROW_WITH_REGEX(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                          "test");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, BadListenerConfigNoFilterChains) {
  const std::string yaml = R"EOF(
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
  )EOF";

  EXPECT_THROW_WITH_REGEX(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                          "no filter chains specified");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, BadFilterConfig) {
  const std::string yaml = R"EOF(
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters:
  - foo: type
    name: name
  name: foo
  )EOF";

  EXPECT_THROW_WITH_REGEX(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                          "foo");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, BadConnectionLessUdpConfigWithFilterChain) {
  const std::string yaml = R"EOF(
address:
  socket_address:
    protocol: UDP
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  name: foo
  )EOF";

  EXPECT_THROW_WITH_REGEX(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                          "1 filter chain\\(s\\) specified for connection-less UDP listener");
}

class NonTerminalFilterFactory : public Configuration::NamedNetworkFilterConfigFactory {
public:
  // Configuration::NamedNetworkFilterConfigFactory
  absl::StatusOr<Network::FilterFactoryCb>
  createFilterFactoryFromProto(const Protobuf::Message&,
                               Server::Configuration::FactoryContext&) override {
    return [](Network::FilterManager&) -> void {};
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<
        test::extensions::listener_managers::listener_manager::NonTerminalFilter>();
  }

  std::string name() const override { return "non_terminal"; }
};

TEST_P(ListenerManagerImplWithRealFiltersTest, TerminalNotLast) {
  NonTerminalFilterFactory filter;
  Registry::InjectFactory<Configuration::NamedNetworkFilterConfigFactory> registered(filter);

  const std::string yaml = R"EOF(
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters:
  - name: non_terminal
    typed_config:
      "@type": type.googleapis.com/test.extensions.listener_managers.listener_manager.NonTerminalFilter
  name: foo
  )EOF";

  EXPECT_THROW_WITH_REGEX(
      addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
      "Error: non-terminal filter named non_terminal of type non_terminal is the last "
      "filter in a network filter chain.");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, NotTerminalLast) {
  const std::string yaml = R"EOF(
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters:
  - name: envoy.filters.network.tcp_proxy
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.network.tcp_proxy.v3.TcpProxy
      stat_prefix: tcp
      cluster: cluster
  - name: unknown_but_will_not_be_processed
  name: foo
  )EOF";

  EXPECT_THROW_WITH_REGEX(
      addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
      "Error: terminal filter named envoy.filters.network.tcp_proxy of type "
      "envoy.filters.network.tcp_proxy must be the last filter in a network filter chain.");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, BadFilterName) {
  const std::string yaml = R"EOF(
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters:
  - name: invalid
  name: foo
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
      "Didn't find a registered implementation for 'invalid' with type URL: ''");
}

class TestStatsConfigFactory : public Configuration::NamedNetworkFilterConfigFactory {
public:
  // Configuration::NamedNetworkFilterConfigFactory
  absl::StatusOr<Network::FilterFactoryCb> createFilterFactoryFromProto(
      const Protobuf::Message&,
      Configuration::FactoryContext& filter_chain_factory_context) override {
    return commonFilterFactory(filter_chain_factory_context);
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<
        test::extensions::listener_managers::listener_manager::TestStatsFilter>();
  }

  std::string name() const override { return "stats_test"; }

  bool isTerminalFilterByProto(const Protobuf::Message&,
                               Server::Configuration::ServerFactoryContext&) override {
    return true;
  }

private:
  Network::FilterFactoryCb commonFilterFactory(Configuration::FactoryContext& context) {
    context.scope().counterFromString("bar").inc();
    return [](Network::FilterManager&) -> void {};
  }
};

TEST_P(ListenerManagerImplWithRealFiltersTest, StatsScopeTest) {
  TestStatsConfigFactory filter;
  Registry::InjectFactory<Configuration::NamedNetworkFilterConfigFactory> registered(filter);

  const std::string yaml = R"EOF(
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
bind_to_port: false
filter_chains:
- filters:
  - name: stats_test
    typed_config:
      "@type": type.googleapis.com/test.extensions.listener_managers.listener_manager.TestStatsFilter
  name: foo
  )EOF";

  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::NoBind, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  manager_->listeners().front().get().listenerScope().counterFromString("foo").inc();

  EXPECT_EQ(1UL, server_.stats_store_.counterFromString("bar").value());
  EXPECT_EQ(1UL, server_.stats_store_.counterFromString("listener.127.0.0.1_1234.foo").value());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, UsingAddressAsStatsPrefixForMultipleAddresses) {
  TestStatsConfigFactory filter;
  Registry::InjectFactory<Configuration::NamedNetworkFilterConfigFactory> registered(filter);

  const std::string yaml = R"EOF(
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.2
      port_value: 4567
bind_to_port: false
filter_chains:
- filters:
  - name: stats_test
    typed_config:
      "@type": type.googleapis.com/test.extensions.listener_managers.listener_manager.TestStatsFilter
  name: foo
  )EOF";

  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::NoBind, _, 0))
      .Times(2);
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  manager_->listeners().front().get().listenerScope().counterFromString("foo").inc();

  EXPECT_EQ(1UL, server_.stats_store_.counterFromString("bar").value());
  EXPECT_EQ(1UL, server_.stats_store_.counterFromString("listener.127.0.0.1_1234.foo").value());
}

TEST_P(ListenerManagerImplTest, ListenerWithTargetNetworkNamespace) {
  constexpr absl::string_view listener_yaml_tmpl = R"EOF(
name: listener_with_ns
address:
  socket_address:
    address: 127.0.0.1
    port_value: 0
    network_namespace_filepath: "{}"
filter_chains:
- filters:
  - name: envoy.filters.network.tcp_proxy
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.network.tcp_proxy.v3.TcpProxy
      stat_prefix: tcp
      cluster: cluster_0
)EOF";

  const std::string namespace_path = "/var/run/netns/test_listener_ns";
  envoy::config::listener::v3::Listener listener_config =
      parseListenerFromV3Yaml(fmt::format(listener_yaml_tmpl, namespace_path));

  // Adding the listener succeeds on every platform: the network namespace is entered when the
  // (mocked) listener factory creates the socket, and it has no effect on platforms other than
  // Linux.
  EXPECT_OK(manager_->addOrUpdateListener(listener_config, "", true));
}

#if defined(__linux__)
// A listener in a network namespace whose path can no longer be opened still inherits its socket
// from the hot restart parent: the parent's socket is already bound inside that namespace, so the
// namespace is not entered when the parent has a socket to hand over.
TEST_P(ListenerManagerImplTest, InheritParentListenSocketWithoutEnteringNetworkNamespace) {
  ProdListenerComponentFactory real_listener_factory(server_);
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
    network_namespace_filepath: /var/run/netns/removed
filter_chains:
- filters: []
  )EOF";

  const int parent_fd = os_sys_calls_actual_.socket(AF_INET, SOCK_STREAM, 0).return_value_;
  ASSERT_GE(parent_fd, 0);
  EXPECT_CALL(server_.hot_restart_,
              duplicateParentListenSocket("tcp://127.0.0.1:1234", 0, "/var/run/netns/removed"))
      .WillOnce(Return(parent_fd));
  // The namespace file is never opened.
  EXPECT_CALL(os_sys_calls_, open(_, _)).Times(0);

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, _, _, 0))
      .WillOnce([&real_listener_factory](const Network::Address::InstanceConstSharedPtr& address,
                                         Network::Socket::Type socket_type,
                                         const Network::Socket::OptionsSharedPtr& options,
                                         ListenerComponentFactory::BindType bind_type,
                                         const Network::SocketCreationOptions& creation_options,
                                         uint32_t worker_index) {
        return real_listener_factory.createListenSocket(address, socket_type, options, bind_type,
                                                        creation_options, worker_index);
      });
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
}

// Without a parent socket to inherit, a network namespace path that cannot be opened still fails
// the listener.
TEST_P(ListenerManagerImplTest, MissingNetworkNamespaceWithoutParentListenSocketFails) {
  ProdListenerComponentFactory real_listener_factory(server_);
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
    network_namespace_filepath: /var/run/netns/removed
filter_chains:
- filters: []
  )EOF";

  EXPECT_CALL(server_.hot_restart_,
              duplicateParentListenSocket("tcp://127.0.0.1:1234", 0, "/var/run/netns/removed"))
      .WillOnce(Return(-1));
  // Opening the current namespace succeeds; opening the target namespace fails.
  EXPECT_CALL(os_sys_calls_, open(_, _))
      .WillRepeatedly([](const char* pathname, int) -> Api::SysCallIntResult {
        if (absl::EndsWith(pathname, "/ns/net")) {
          return {3, 0};
        }
        return {-1, ENOENT};
      });

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, _, _, 0))
      .WillOnce([&real_listener_factory](const Network::Address::InstanceConstSharedPtr& address,
                                         Network::Socket::Type socket_type,
                                         const Network::Socket::OptionsSharedPtr& options,
                                         ListenerComponentFactory::BindType bind_type,
                                         const Network::SocketCreationOptions& creation_options,
                                         uint32_t worker_index) {
        return real_listener_factory.createListenSocket(address, socket_type, options, bind_type,
                                                        creation_options, worker_index);
      });
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_THAT(manager_->addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml), "", true)
                  .status()
                  .message(),
              HasSubstr("failed to open netns file /var/run/netns/removed"));
  EXPECT_EQ(
      1UL,
      server_.stats_store_.counterFromString("listener_manager.listener_create_failure").value());
}
#endif

// A listen socket from the hot restart parent keeps the IPV6_V6ONLY mode it bound with, so a
// listener whose ipv4_compat changed across the restart opens a new socket. The parent's socket
// is fd 1000 with the given mode, and a new socket is fd 1001.
absl::StatusOr<Network::SocketSharedPtr> createListenSocketWithParentSocket(
    Server::Instance& server, MockHotRestart& hot_restart, Api::MockOsSysCalls& os_sys_calls,
    bool parent_v6only, bool listener_v6only, const std::string& ip = "::",
    ListenerComponentFactory::BindType bind_type = ListenerComponentFactory::BindType::ReusePort,
    Network::Socket::Type socket_type = Network::Socket::Type::Stream,
    bool parent_reuse_port = true, uint32_t worker_index = 0) {
  const int value = parent_v6only ? 1 : 0;
  os_sys_calls.setsockopt(1000, IPPROTO_IPV6, IPV6_V6ONLY, &value, sizeof(value));
  const int reuse_port = parent_reuse_port ? 1 : 0;
  os_sys_calls.setsockopt(1000, SOL_SOCKET, SO_REUSEPORT, &reuse_port, sizeof(reuse_port));
  const absl::string_view scheme =
      socket_type == Network::Socket::Type::Stream ? "tcp://" : "udp://";
  EXPECT_CALL(hot_restart, duplicateParentListenSocket(absl::StrCat(scheme, "[", ip, "]:1234"),
                                                       worker_index, ""))
      .WillOnce(Return(1000));
  ON_CALL(os_sys_calls, socket(AF_INET6, _, _))
      .WillByDefault(Return(Api::SysCallSocketResult{1001, 0}));
  ProdListenerComponentFactory real_listener_factory(server);
  return real_listener_factory.createListenSocket(
      std::make_shared<Network::Address::Ipv6Instance>(ip, 1234, nullptr, listener_v6only),
      socket_type, nullptr, bind_type, {}, worker_index);
}

// Verifies the expectations on the socket calls, which drops the catch-all for close() that the
// fixture sets, so the sockets still open close through a stub rather than the real call.
void verifyAndAllowClose(Api::MockOsSysCalls& os_sys_calls) {
  testing::Mock::VerifyAndClearExpectations(&os_sys_calls);
  EXPECT_CALL(os_sys_calls, close(_)).WillRepeatedly(Return(Api::SysCallIntResult{0, 0}));
}

// A UDP listener keeps the parent's sockets, which keep receiving through the parent's drain.
TEST_P(ListenerManagerImplTest, InheritParentUdpListenSocketWithOtherV6only) {
  EXPECT_CALL(os_sys_calls_, close(1000)).Times(0);
  auto socket = createListenSocketWithParentSocket(
      server_, server_.hot_restart_, os_sys_calls_, /*parent_v6only=*/true,
      /*listener_v6only=*/false, "::", ListenerComponentFactory::BindType::ReusePort,
      Network::Socket::Type::Datagram);
  ASSERT_OK(socket);
  EXPECT_EQ(1000, (*socket)->ioHandle().fdDoNotUse());
  verifyAndAllowClose(os_sys_calls_);
}

// A new reuse port socket cannot bind beside a parent socket without reuse port, so the listener
// keeps the parent's socket whatever its IPV6_V6ONLY mode.
TEST_P(ListenerManagerImplTest, InheritParentListenSocketWithOtherV6onlyWhenParentLacksReusePort) {
  EXPECT_CALL(os_sys_calls_, close(1000)).Times(0);
  absl::StatusOr<Network::SocketSharedPtr> socket;
  EXPECT_LOG_CONTAINS("warn", "keeps the socket for address [::]:1234 from the hot restart parent",
                      socket = createListenSocketWithParentSocket(
                          server_, server_.hot_restart_, os_sys_calls_, /*parent_v6only=*/true,
                          /*listener_v6only=*/false,
                          "::", ListenerComponentFactory::BindType::ReusePort,
                          Network::Socket::Type::Stream, /*parent_reuse_port=*/false));
  ASSERT_OK(socket);
  EXPECT_EQ(1000, (*socket)->ioHandle().fdDoNotUse());
  verifyAndAllowClose(os_sys_calls_);
}

// Without reuse port a new socket could not bind beside the parent's socket, so the listener keeps
// the parent's socket whatever its IPV6_V6ONLY mode.
TEST_P(ListenerManagerImplTest,
       InheritParentListenSocketWithOtherV6onlyWhenListenerLacksReusePort) {
  EXPECT_CALL(os_sys_calls_, close(1000)).Times(0);
  absl::StatusOr<Network::SocketSharedPtr> socket;
  EXPECT_LOG_CONTAINS("warn", "keeps the socket for address [::]:1234 from the hot restart parent",
                      socket = createListenSocketWithParentSocket(
                          server_, server_.hot_restart_, os_sys_calls_, /*parent_v6only=*/true,
                          /*listener_v6only=*/false,
                          "::", ListenerComponentFactory::BindType::NoReusePort));
  ASSERT_OK(socket);
  EXPECT_EQ(1000, (*socket)->ioHandle().fdDoNotUse());
  verifyAndAllowClose(os_sys_calls_);
}

// A socket bound to an IPv6 address other than `::` accepts only that address, so the parent's
// socket serves the listener whatever IPV6_V6ONLY mode it reads, which Linux sets at bind and other
// platforms may not.
TEST_P(ListenerManagerImplTest, InheritParentListenSocketOfSpecificAddressWhateverItsV6only) {
  for (const bool parent_v6only : {false, true}) {
    for (const bool listener_v6only : {false, true}) {
      EXPECT_CALL(os_sys_calls_, close(1000)).Times(0);
      auto socket = createListenSocketWithParentSocket(server_, server_.hot_restart_, os_sys_calls_,
                                                       parent_v6only, listener_v6only, "::1");
      ASSERT_OK(socket);
      EXPECT_EQ(1000, (*socket)->ioHandle().fdDoNotUse());
      verifyAndAllowClose(os_sys_calls_);
    }
  }
}

// A socket binds to an IPv4-mapped address only without IPV6_V6ONLY, so its mode is not compared.
TEST_P(ListenerManagerImplTest, InheritParentListenSocketOfIpv4MappedAddressWithIpv4Compat) {
  auto socket = createListenSocketWithParentSocket(server_, server_.hot_restart_, os_sys_calls_,
                                                   /*parent_v6only=*/true,
                                                   /*listener_v6only=*/false, "::ffff:10.0.0.1");
  ASSERT_OK(socket);
  EXPECT_EQ(1000, (*socket)->ioHandle().fdDoNotUse());
}

TEST_P(ListenerManagerImplTest, InheritParentListenSocketWithSameV6only) {
  auto socket = createListenSocketWithParentSocket(server_, server_.hot_restart_, os_sys_calls_,
                                                   /*parent_v6only=*/false,
                                                   /*listener_v6only=*/false);
  ASSERT_OK(socket);
  EXPECT_EQ(1000, (*socket)->ioHandle().fdDoNotUse());
}

TEST_P(ListenerManagerImplTest, ParentListenSocketWithOtherV6onlyIsNotInherited) {
  EXPECT_CALL(os_sys_calls_, close(1000));
  absl::StatusOr<Network::SocketSharedPtr> socket;
  EXPECT_LOG_CONTAINS("info", "opens a new socket for address [::]:1234",
                      socket = createListenSocketWithParentSocket(
                          server_, server_.hot_restart_, os_sys_calls_, /*parent_v6only=*/true,
                          /*listener_v6only=*/false));
  ASSERT_OK(socket);
  EXPECT_EQ(1001, (*socket)->ioHandle().fdDoNotUse());
}

// Each worker asks the parent for its own socket and opens its own, and only the first logs it.
TEST_P(ListenerManagerImplTest, ParentListenSocketWithOtherV6onlyIsNotInheritedForLaterWorker) {
  EXPECT_CALL(os_sys_calls_, close(1000));
  absl::StatusOr<Network::SocketSharedPtr> socket;
  EXPECT_LOG_NOT_CONTAINS(
      "info", "opens a new socket for address",
      socket = createListenSocketWithParentSocket(
          server_, server_.hot_restart_, os_sys_calls_, /*parent_v6only=*/true,
          /*listener_v6only=*/false, "::", ListenerComponentFactory::BindType::ReusePort,
          Network::Socket::Type::Stream, /*parent_reuse_port=*/true, /*worker_index=*/1));
  ASSERT_OK(socket);
  EXPECT_EQ(1001, (*socket)->ioHandle().fdDoNotUse());
}

// Each worker keeps its own socket from the parent, and only the first logs it.
TEST_P(ListenerManagerImplTest, InheritParentListenSocketWithOtherV6onlyForLaterWorker) {
  EXPECT_CALL(os_sys_calls_, close(1000)).Times(0);
  absl::StatusOr<Network::SocketSharedPtr> socket;
  EXPECT_LOG_NOT_CONTAINS(
      "warn", "keeps the socket for address",
      socket = createListenSocketWithParentSocket(
          server_, server_.hot_restart_, os_sys_calls_, /*parent_v6only=*/true,
          /*listener_v6only=*/false, "::", ListenerComponentFactory::BindType::ReusePort,
          Network::Socket::Type::Stream, /*parent_reuse_port=*/false, /*worker_index=*/1));
  ASSERT_OK(socket);
  EXPECT_EQ(1000, (*socket)->ioHandle().fdDoNotUse());
  verifyAndAllowClose(os_sys_calls_);
}

// A parent socket whose reuse port cannot be read is kept, since a new socket may not bind beside
// it.
TEST_P(ListenerManagerImplTest, InheritParentListenSocketWhoseReusePortCannotBeRead) {
  EXPECT_CALL(os_sys_calls_, getsockopt_(_, _, _, _, _)).WillRepeatedly(Return(0));
  EXPECT_CALL(os_sys_calls_, getsockopt_(1000, SOL_SOCKET, SO_REUSEPORT, _, _))
      .WillOnce(Return(-1));
  EXPECT_CALL(os_sys_calls_, close(1000)).Times(0);
  auto socket = createListenSocketWithParentSocket(server_, server_.hot_restart_, os_sys_calls_,
                                                   /*parent_v6only=*/true,
                                                   /*listener_v6only=*/false);
  ASSERT_OK(socket);
  EXPECT_EQ(1000, (*socket)->ioHandle().fdDoNotUse());
  verifyAndAllowClose(os_sys_calls_);
}

// A parent socket whose mode cannot be read is inherited, as before.
TEST_P(ListenerManagerImplTest, InheritParentListenSocketWhoseV6onlyCannotBeRead) {
  EXPECT_CALL(os_sys_calls_, getsockopt_(1000, IPPROTO_IPV6, IPV6_V6ONLY, _, _))
      .WillOnce(Return(-1));
  EXPECT_CALL(os_sys_calls_, close(1000)).Times(0);
  auto socket = createListenSocketWithParentSocket(server_, server_.hot_restart_, os_sys_calls_,
                                                   /*parent_v6only=*/true,
                                                   /*listener_v6only=*/false);
  ASSERT_OK(socket);
  EXPECT_EQ(1000, (*socket)->ioHandle().fdDoNotUse());
  verifyAndAllowClose(os_sys_calls_);
}

TEST_P(ListenerManagerImplTest, InheritV6onlyParentListenSocketForV6onlyListener) {
  auto socket = createListenSocketWithParentSocket(server_, server_.hot_restart_, os_sys_calls_,
                                                   /*parent_v6only=*/true,
                                                   /*listener_v6only=*/true);
  ASSERT_OK(socket);
  EXPECT_EQ(1000, (*socket)->ioHandle().fdDoNotUse());
}

TEST_P(ListenerManagerImplTest, DualStackParentListenSocketIsNotInheritedForV6onlyListener) {
  EXPECT_CALL(os_sys_calls_, close(1000));
  auto socket = createListenSocketWithParentSocket(server_, server_.hot_restart_, os_sys_calls_,
                                                   /*parent_v6only=*/false,
                                                   /*listener_v6only=*/true);
  ASSERT_OK(socket);
  EXPECT_EQ(1001, (*socket)->ioHandle().fdDoNotUse());
  // The new socket has the mode of the listener.
  int v6only = 0;
  socklen_t size = sizeof(v6only);
  EXPECT_EQ(
      0, os_sys_calls_.getsockopt(1001, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, &size).return_value_);
  EXPECT_EQ(1, v6only);
}

TEST_P(ListenerManagerImplTest, InheritParentListenSocketWithOtherV6onlyWhenGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.listener_socket_reuse_compares_v6only", "false"}});
  auto socket = createListenSocketWithParentSocket(server_, server_.hot_restart_, os_sys_calls_,
                                                   /*parent_v6only=*/true,
                                                   /*listener_v6only=*/false);
  ASSERT_OK(socket);
  EXPECT_EQ(1000, (*socket)->ioHandle().fdDoNotUse());
}

TEST_P(ListenerManagerImplTest, MultipleSocketTypeSpecifiedInAddresses) {
  const std::string yaml = R"EOF(
    name: "foo"
    address:
      socket_address:
        protocol: TCP
        address: "::0"
        port_value: 13332
    additional_addresses:
    - address:
        socket_address:
          protocol: TCP
          address: "::0"
          port_value: 13333
    - address:
        socket_address:
          protocol: UDP
          address: "::0"
          port_value: 13334
    filter_chains:
    - filters: []
  )EOF";

  EXPECT_EQ(
      manager_->addOrUpdateListener(parseListenerFromV3Yaml(yaml), "", true).status().message(),
      "listener foo: has different socket type. The listener only "
      "support same socket type for all the addresses.");
}

TEST_P(ListenerManagerImplTest, RejectNoAddresses) {
  const std::string yaml = R"EOF(
    name: "foo"
    connection_balance_config:
      exact_balance: {}
  )EOF";

  EXPECT_EQ(
      manager_->addOrUpdateListener(parseListenerFromV3Yaml(yaml), "", true).status().message(),
      "error adding listener named 'foo': address is necessary");
}

TEST_P(ListenerManagerImplTest, RejectMutlipleInternalAddresses) {
  const std::string yaml = R"EOF(
    name: "foo"
    address:
      envoy_internal_address:
        server_listener_name: a_listener_name_1
    additional_addresses:
    - address:
        envoy_internal_address:
          server_listener_name: a_listener_name_1
    - address:
        envoy_internal_address:
          server_listener_name: a_listener_name_2
    filter_chains:
    - filters: []
  )EOF";

  EXPECT_EQ(
      manager_->addOrUpdateListener(parseListenerFromV3Yaml(yaml), "", true).status().message(),
      "error adding listener named 'foo': use internal_listener field "
      "instead of address for internal listeners");

  const std::string yaml2 = R"EOF(
    name: "foo"
    address:
      socket_address:
        protocol: TCP
        address: "::0"
        port_value: 13332
    additional_addresses:
    - address:
        envoy_internal_address:
          server_listener_name: a_listener_name_1
    - address:
        envoy_internal_address:
          server_listener_name: a_listener_name_2
    filter_chains:
    - filters: []
  )EOF";

  EXPECT_EQ(
      manager_->addOrUpdateListener(parseListenerFromV3Yaml(yaml2), "", true).status().message(),
      "error adding listener named 'foo': use internal_listener field "
      "instead of address for internal listeners");

  const std::string yaml3 = R"EOF(
    name: "foo"
    address:
      envoy_internal_address:
        server_listener_name: a_listener_name_1
    additional_addresses:
    - address:
        socket_address:
          protocol: TCP
          address: "::0"
          port_value: 13332
    filter_chains:
    - filters: []
  )EOF";

  EXPECT_EQ(
      manager_->addOrUpdateListener(parseListenerFromV3Yaml(yaml3), "", true).status().message(),
      "error adding listener named 'foo': use internal_listener field "
      "instead of address for internal listeners");
}

TEST_P(ListenerManagerImplTest, RejectIpv4CompatOnIpv4Address) {
  const std::string yaml = R"EOF(
    name: "foo"
    address:
      socket_address:
        address: "0.0.0.0"
        port_value: 13333
        ipv4_compat: true
    filter_chains:
    - filters: []
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                            "Only IPv6 address '::' or valid IPv4-mapped IPv6 address can set "
                            "ipv4_compat: 0.0.0.0:13333");
}

TEST_P(ListenerManagerImplTest, RejectIpv4CompatOnNonIpv4MappedIpv6address) {
  const std::string yaml = R"EOF(
    name: "foo"
    address:
      socket_address:
        address: "::1"
        port_value: 13333
        ipv4_compat: true
    filter_chains:
    - filters: []
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
      "Only IPv6 address '::' or valid IPv4-mapped IPv6 address can set ipv4_compat: [::1]:13333");
}

TEST_P(ListenerManagerImplTest, RejectIpv4CompatOnNonIpv4MappedIpv6AdditionalAddress) {
  const std::string yaml = R"EOF(
    name: "foo"
    address:
      socket_address:
        address: "::"
        port_value: 13333
        ipv4_compat: true
    additional_addresses:
    - address:
        socket_address:
          address: "::1"
          port_value: 13334
          ipv4_compat: true
    filter_chains:
    - filters: []
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
      "Only IPv6 address '::' or valid IPv4-mapped IPv6 address can set ipv4_compat: [::1]:13334");
}

TEST_P(ListenerManagerImplTest, AcceptIpv4CompatOnIpv4AdditionalAddress) {
  const std::string yaml = R"EOF(
    name: "foo"
    address:
      socket_address:
        address: "::"
        port_value: 13333
        ipv4_compat: true
    additional_addresses:
    - address:
        socket_address:
          address: "0.0.0.0"
          port_value: 13334
          ipv4_compat: true
    filter_chains:
    - filters: []
  )EOF";

  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)));
}

// A UDP listener does not find its IPv6 addresses by their IPv4-mapped addresses.
TEST_P(ListenerManagerImplTest, AcceptIpv4CompatOnNonIpv4MappedIpv6AdditionalAddressOfUdpListener) {
  const std::string yaml = R"EOF(
    name: "foo"
    address:
      socket_address:
        address: "::"
        protocol: UDP
        port_value: 13333
        ipv4_compat: true
    additional_addresses:
    - address:
        socket_address:
          address: "::1"
          protocol: UDP
          port_value: 13334
          ipv4_compat: true
  )EOF";

  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)));
}

TEST_P(ListenerManagerImplTest, AcceptIpv4CompatOnIpv6AnyAddress) {
  const std::string yaml = R"EOF(
    name: "foo"
    address:
      socket_address:
        address: "::"
        port_value: 13333
        ipv4_compat: true
    filter_chains:
    - filters: []
  )EOF";

  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)));
}

TEST_P(ListenerManagerImplTest, AcceptIpv4CompatOnNonCanonicalIpv6AnyAddress) {
  const std::string yaml = R"EOF(
    name: "foo"
    address:
      socket_address:
        address: "::0"
        port_value: 13333
        ipv4_compat: true
    filter_chains:
    - filters: []
  )EOF";

  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)));
}

TEST_P(ListenerManagerImplTest, RejectListenerWithSocketAddressWithInternalListenerConfig) {
  const std::string yaml = R"EOF(
    name: "foo"
    address:
      socket_address:
        address: 127.0.0.1
        port_value: 1234
    internal_listener: {}
    filter_chains:
    - filters: []
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                            "error adding listener 'foo': address should not be used "
                            "when an internal listener config is provided");
}

TEST_P(ListenerManagerImplTest, RejectListenerWithInternalListenerAddress) {
  const std::string yaml = R"EOF(
    name: "foo"
    address:
      envoy_internal_address:
        server_listener_name: test
    filter_chains:
    - filters: []
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                            "error adding listener named 'foo': use internal_listener field "
                            "instead of address for internal listeners");
}

TEST_P(ListenerManagerImplTest, RejectListenerWithInternalAndApiListener) {
  const std::string yaml = R"EOF(
    name: "foo"
    internal_listener: {}
    api_listener:
      api_listener:
        "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager
        stat_prefix: hcm
        route_config:
          name: api_router
          virtual_hosts:
            - name: api
              domains:
                - "*"
              routes:
                - match:
                    prefix: "/"
                  route:
                    cluster: dynamic_forward_proxy_cluster
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
      "error adding listener named 'foo': api_listener and internal_listener cannot be both set");
}

TEST_P(ListenerManagerImplTest, RejectTcpOptionsWithInternalListenerConfig) {
  const std::string yaml = R"EOF(
    name: "foo"
    internal_listener: {}
    filter_chains:
    - filters: []
  )EOF";

  auto listener = parseListenerFromV3Yaml(yaml);
  auto listener_mutators = std::vector<std::function<void(envoy::config::listener::v3::Listener&)>>{
      [](envoy::config::listener::v3::Listener& l) {
        l.mutable_connection_balance_config()->mutable_exact_balance();
      },
      [](envoy::config::listener::v3::Listener& l) { l.mutable_enable_reuse_port(); },
      [](envoy::config::listener::v3::Listener& l) { l.mutable_freebind()->set_value(true); },
      [](envoy::config::listener::v3::Listener& l) { l.mutable_tcp_backlog_size(); },
      [](envoy::config::listener::v3::Listener& l) { l.mutable_tcp_fast_open_queue_length(); },
      [](envoy::config::listener::v3::Listener& l) { l.mutable_transparent()->set_value(true); },

  };
  for (const auto& f : listener_mutators) {
    auto new_listener = listener;
    f(new_listener);
    EXPECT_EQ(ListenerImpl::create(new_listener, "version", *manager_, "foo", true, false,
                                   /*hash=*/static_cast<uint64_t>(0), /*serialized_hash=*/0)
                  .status()
                  .message(),
              "error adding listener named 'foo': has "
              "unsupported tcp listener feature");
  }
  {
    auto new_listener = listener;
    new_listener.mutable_socket_options()->Add();
    EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(new_listener), EnvoyException,
                              "error adding listener named 'foo': does "
                              "not support socket option")
  }
  {
    auto new_listener = listener;
    new_listener.set_enable_mptcp(true);
    EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(new_listener), EnvoyException,
                              "listener foo: enable_mptcp can only be used with IP addresses")
  }
}

TEST_P(ListenerManagerImplTest, NotDefaultListenerFiltersTimeout) {
  const std::string yaml = R"EOF(
    name: "foo"
    address:
      socket_address: { address: 127.0.0.1, port_value: 10000 }
    filter_chains:
    - filters:
    listener_filters_timeout: 0s
  )EOF";

  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)));
  EXPECT_EQ(std::chrono::milliseconds(),
            manager_->listeners().front().get().listenerFiltersTimeout());
}

TEST_P(ListenerManagerImplTest, ModifyOnlyDrainType) {
  InSequence s;

  // Add foo listener.
  const std::string listener_foo_yaml = R"EOF(
    name: "foo"
    address:
      socket_address: { address: 127.0.0.1, port_value: 10000 }
    filter_chains:
    - filters:
    drain_type: MODIFY_ONLY
  )EOF";

  ListenerHandle* listener_foo =
      expectListenerCreate(false, true, envoy::config::listener::v3::Listener::MODIFY_ONLY);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  EXPECT_CALL(*listener_foo, onDestroy());
}

TEST_P(ListenerManagerImplTest, AddListenerAddressNotMatching) {
  time_system_.setSystemTime(std::chrono::milliseconds(1001001001001));

  InSequence s;

  auto* lds_api = new MockLdsApi();
  EXPECT_CALL(listener_factory_, createLdsApi_(_, _)).WillOnce(Return(lds_api));
  envoy::config::core::v3::ConfigSource lds_config;
  manager_->createLdsApi(lds_config, nullptr);

  // Add foo listener.
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains: {}
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml), "version1"));
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);
  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return("version1"));
  checkConfigDump(R"EOF(
version_info: version1
static_listeners:
dynamic_listeners:
  - name: foo
    warming_state:
      version_info: version1
      listener:
        "@type": type.googleapis.com/envoy.config.listener.v3.Listener
        name: foo
        address:
          socket_address:
            address: 127.0.0.1
            port_value: 1234
        filter_chains: {}
      last_updated:
        seconds: 1001001001
        nanos: 1000000
)EOF");

  // Update foo listener, but with a different address.
  const std::string listener_foo_different_address_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1235
filter_chains: {}
  )EOF";

  time_system_.setSystemTime(std::chrono::milliseconds(2002002002002));

  ListenerHandle* listener_foo_different_address = expectListenerCreate(false, true);
  // Another socket should be created.
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_different_address_yaml),
                                  "version2"));
  checkStats(__LINE__, 1, 1, 0, 0, 1, 0, 0);
  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return("version2"));
  checkConfigDump(R"EOF(
version_info: version2
static_listeners:
dynamic_listeners:
  - name: foo
    warming_state:
      version_info: version2
      listener:
        "@type": type.googleapis.com/envoy.config.listener.v3.Listener
        name: foo
        address:
          socket_address:
            address: 127.0.0.1
            port_value: 1235
        filter_chains: {}
      last_updated:
        seconds: 2002002002
        nanos: 2000000
)EOF");

  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
  worker_->callAddCompletion();

  time_system_.setSystemTime(std::chrono::milliseconds(3003003003003));

  // Add baz listener, this time requiring initializing.
  const std::string listener_baz_yaml = R"EOF(
name: baz
address:
  socket_address:
    address: "127.0.0.1"
    port_value: 1236
filter_chains: {}
  )EOF";

  ListenerHandle* listener_baz = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_baz->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_baz_yaml), "version3"));
  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return("version3"));
  checkConfigDump(R"EOF(
version_info: version3
static_listeners:
dynamic_listeners:
  - name: foo
    active_state:
      version_info: version2
      listener:
        "@type": type.googleapis.com/envoy.config.listener.v3.Listener
        name: foo
        address:
          socket_address:
            address: 127.0.0.1
            port_value: 1235
        filter_chains: {}
      last_updated:
        seconds: 2002002002
        nanos: 2000000
  - name: baz
    warming_state:
      version_info: version3
      listener:
        "@type": type.googleapis.com/envoy.config.listener.v3.Listener
        name: baz
        address:
          socket_address:
            address: 127.0.0.1
            port_value: 1236
        filter_chains: {}
      last_updated:
        seconds: 3003003003
        nanos: 3000000
)EOF");

  time_system_.setSystemTime(std::chrono::milliseconds(4004004004004));

  const std::string listener_baz_different_address_yaml = R"EOF(
name: baz
address:
  socket_address:
    address: "127.0.0.1"
    port_value: 1237
filter_chains: {}
  )EOF";

  // Modify the address of a warming listener.
  ListenerHandle* listener_baz_different_address = expectListenerCreate(true, true);
  // Another socket should be created.
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(*listener_baz, onDestroy()).WillOnce([listener_baz]() -> void {
    listener_baz->target_.ready();
  });
  EXPECT_CALL(listener_baz_different_address->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_baz_different_address_yaml),
                                  "version4"));
  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return("version4"));
  checkConfigDump(R"EOF(
version_info: version4
static_listeners:
dynamic_listeners:
  - name: foo
    active_state:
      version_info: version2
      listener:
        "@type": type.googleapis.com/envoy.config.listener.v3.Listener
        name: foo
        address:
          socket_address:
            address: 127.0.0.1
            port_value: 1235
        filter_chains: {}
      last_updated:
        seconds: 2002002002
        nanos: 2000000
  - name: baz
    warming_state:
      version_info: version4
      listener:
        "@type": type.googleapis.com/envoy.config.listener.v3.Listener
        name: baz
        address:
          socket_address:
            address: 127.0.0.1
            port_value: 1237
        filter_chains: {}
      last_updated:
        seconds: 4004004004
        nanos: 4000000
)EOF");

  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_baz_different_address->target_.ready();
  worker_->callAddCompletion();

  EXPECT_CALL(*listener_foo_different_address, onDestroy());
  EXPECT_CALL(*listener_baz_different_address, onDestroy());
}

// Make sure that a listener creation does not fail on IPv4 only setups when FilterChainMatch is not
// specified and we try to create default CidrRange. See makeCidrListEntry function for
// more details.
TEST_P(ListenerManagerImplTest, AddListenerOnIpv4OnlySetups) {
  InSequence s;

  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
drain_type: default
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, true);

  ON_CALL(os_sys_calls_, socket(AF_INET, _, 0))
      .WillByDefault(Return(Api::SysCallSocketResult{5, 0}));
  ON_CALL(os_sys_calls_, socket(AF_INET6, _, 0))
      .WillByDefault(Return(Api::SysCallSocketResult{INVALID_SOCKET, 0}));
  ON_CALL(os_sys_calls_, close(_)).WillByDefault(Return(Api::SysCallIntResult{0, 0}));

  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));

  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);
  EXPECT_CALL(*listener_foo, onDestroy());
}

// Make sure that a listener creation does not fail on IPv6 only setups when FilterChainMatch is not
// specified and we try to create default CidrRange. See makeCidrListEntry function for
// more details.
TEST_P(ListenerManagerImplTest, AddListenerOnIpv6OnlySetups) {
  InSequence s;

  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: "::0001"
    port_value: 1234
filter_chains:
- filters: []
drain_type: default
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, true);

  ON_CALL(os_sys_calls_, socket(AF_INET, _, 0))
      .WillByDefault(Return(Api::SysCallSocketResult{INVALID_SOCKET, 0}));
  ON_CALL(os_sys_calls_, socket(AF_INET6, _, 0))
      .WillByDefault(Return(Api::SysCallSocketResult{5, 0}));
  ON_CALL(os_sys_calls_, close(_)).WillByDefault(Return(Api::SysCallIntResult{0, 0}));

  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));

  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);
  EXPECT_CALL(*listener_foo, onDestroy());
}

// Make sure that a listener that is not added_via_api cannot be updated or removed.
TEST_P(ListenerManagerImplTest, UpdateRemoveNotModifiableListener) {
  time_system_.setSystemTime(std::chrono::milliseconds(1001001001001));

  InSequence s;

  // Add foo listener.
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, false);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml), "", false));
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);
  checkConfigDump(R"EOF(
static_listeners:
  listener:
    "@type": type.googleapis.com/envoy.config.listener.v3.Listener
    name: "foo"
    address:
      socket_address:
        address: "127.0.0.1"
        port_value: 1234
    filter_chains: {}
  last_updated:
    seconds: 1001001001
    nanos: 1000000
)EOF");

  // Update foo listener. Should be blocked.
  const std::string listener_foo_update1_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters:
  - name: fake
  )EOF";

  EXPECT_FALSE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml), "", false));
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  // Remove foo listener. Should be blocked.
  EXPECT_FALSE(manager_->removeListener("foo"));
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  EXPECT_CALL(*listener_foo, onDestroy());
}

// Tests that when listener tears down, server's initManager is notified.
TEST_P(ListenerManagerImplTest, ListenerTeardownNotifiesServerInitManager) {
  time_system_.setSystemTime(std::chrono::milliseconds(1001001001001));

  InSequence s;

  auto* lds_api = new MockLdsApi();
  EXPECT_CALL(listener_factory_, createLdsApi_(_, _)).WillOnce(Return(lds_api));
  envoy::config::core::v3::ConfigSource lds_config;
  manager_->createLdsApi(lds_config, nullptr);

  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return(""));
  checkConfigDump(R"EOF(
static_listeners:
)EOF");

  const std::string listener_foo_yaml = R"EOF(
name: "foo"
address:
  socket_address:
    address: "127.0.0.1"
    port_value: 1234
filter_chains: {}
  )EOF";

  const std::string listener_foo_address_update_yaml = R"EOF(
name: "foo"
address:
  socket_address:
    address: "127.0.0.1"
    port_value: 1235
filter_chains: {}
  )EOF";

  Init::ManagerImpl server_init_mgr("server-init-manager");
  Init::ExpectableWatcherImpl server_init_watcher("server-init-watcher");
  { // Add and remove a listener before starting workers.
    ListenerHandle* listener_foo = expectListenerCreate(true, true);
    // With "envoy.restart_features.defer_worker_routing_init" the init target is registered with
    // the server init manager after socket creation, otherwise at the end of the ListenerImpl
    // constructor.
    if (Runtime::runtimeFeatureEnabled("envoy.restart_features.defer_worker_routing_init")) {
      EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
      EXPECT_CALL(server_, initManager()).WillOnce(ReturnRef(server_init_mgr));
    } else {
      EXPECT_CALL(server_, initManager()).WillOnce(ReturnRef(server_init_mgr));
      EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
    }
    EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml), "version1"));
    checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

    EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return("version1"));
    checkConfigDump(R"EOF(
version_info: version1
static_listeners:
dynamic_listeners:
  - name: foo
    warming_state:
      version_info: version1
      listener:
        "@type": type.googleapis.com/envoy.config.listener.v3.Listener
        name: foo
        address:
          socket_address:
            address: 127.0.0.1
            port_value: 1234
        filter_chains: {}
      last_updated:
        seconds: 1001001001
        nanos: 1000000
)EOF");
    EXPECT_CALL(listener_foo->target_, initialize());
    server_init_mgr.initialize(server_init_watcher);
    // Since listener_foo->target_ is not ready, the listener's listener_init_target will not be
    // ready until the destruction happens.
    server_init_watcher.expectReady();
    EXPECT_CALL(*listener_foo, onDestroy());
    EXPECT_TRUE(manager_->removeListener("foo"));
  }
  // Listener foo's listener_init_target_ is the only target added to server_init_mgr.
  EXPECT_EQ(server_init_mgr.state(), Init::Manager::State::Initialized);

  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return(""));
  checkConfigDump(R"EOF(
static_listeners:
)EOF");

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Now add new version listener foo after workers start, note it's fine that server_init_mgr is
  // initialized, as no target will be added to it.
  time_system_.setSystemTime(std::chrono::milliseconds(2002002002002));
  EXPECT_CALL(server_, initManager()).Times(0); // No target added to server init manager.
  server_init_watcher.expectReady().Times(0);
  {
    ListenerHandle* listener_foo2 = expectListenerCreate(true, true);
    EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
    // Version 2 listener will be initialized by listener manager directly.
    EXPECT_CALL(listener_foo2->target_, initialize());
    EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml), "version2"));
    // Version2 is in warming list as listener_foo2->target_ is not ready yet.
    checkStats(__LINE__, /*added=*/2, 0, /*removed=*/1, /*warming=*/1, 0, 0, 0);
    EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return("version2"));
    checkConfigDump(R"EOF(
  version_info: version2
  static_listeners:
  dynamic_listeners:
    - name: foo
      warming_state:
        version_info: version2
        listener:
          "@type": type.googleapis.com/envoy.config.listener.v3.Listener
          name: foo
          address:
            socket_address:
              address: 127.0.0.1
              port_value: 1234
          filter_chains: {}
        last_updated:
          seconds: 2002002002
          nanos: 2000000
  )EOF");

    // Delete foo-listener again.
    EXPECT_CALL(*listener_foo2, onDestroy());
    EXPECT_TRUE(manager_->removeListener("foo"));
  }
}

// A listener and an update of it, before the workers start.
constexpr absl::string_view ListenerFooYaml = R"EOF(
name: "foo"
address:
  socket_address:
    address: "127.0.0.1"
    port_value: 1234
filter_chains: {}
  )EOF";
constexpr absl::string_view ListenerFooUpdateYaml = R"EOF(
name: "foo"
address:
  socket_address:
    address: "127.0.0.1"
    port_value: 1234
per_connection_buffer_limit_bytes: 10
filter_chains: {}
  )EOF";

// An update before the workers start keeps the server waiting for the new version of the listener,
// also when the replaced version holds the last target that the server waits for.
TEST_P(ListenerManagerImplTest, UpdateBeforeWorkersStartWaitsForTheNewListener) {
  Init::ManagerImpl server_init_mgr("server-init-manager");
  Init::ExpectableWatcherImpl server_init_watcher("server-init-watcher");
  ON_CALL(server_, initManager()).WillByDefault(ReturnRef(server_init_mgr));
  testing::StrictMock<MockListenerUpdateCallbacks> callbacks;
  auto callbacks_handle = manager_->addListenerUpdateCallbacks(callbacks);

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(callbacks, onListenerAddOrUpdate(absl::string_view("foo"), _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(std::string(ListenerFooYaml))));
  EXPECT_CALL(listener_foo->target_, initialize());
  server_init_mgr.initialize(server_init_watcher);

  ListenerHandle* listener_foo_update = expectListenerCreate(true, true);
  EXPECT_CALL(listener_foo_update->target_, initialize());
  EXPECT_CALL(callbacks, onListenerAddOrUpdate(absl::string_view("foo"), _));
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(std::string(ListenerFooUpdateYaml))));
  EXPECT_EQ(Init::Manager::State::Initializing, server_init_mgr.state());

  server_init_watcher.expectReady();
  listener_foo_update->target_.ready();
  EXPECT_EQ(Init::Manager::State::Initialized, server_init_mgr.state());
  EXPECT_CALL(*listener_foo_update, onDestroy());
}

// An update before the workers start reaches the listener update callbacks before the workers
// start, also when destroying the replaced version finishes the server initialization.
TEST_P(ListenerManagerImplTest, UpdateBeforeWorkersStartNotifiesBeforeTheWorkersStart) {
  Init::ManagerImpl server_init_mgr("server-init-manager");
  // Like the server, the watcher starts the workers once the initialization completes.
  Init::WatcherImpl server_init_watcher("server-init-watcher", [this]() {
    EXPECT_TRUE(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()).ok());
  });
  ON_CALL(server_, initManager()).WillByDefault(ReturnRef(server_init_mgr));
  testing::StrictMock<MockListenerUpdateCallbacks> callbacks;
  auto callbacks_handle = manager_->addListenerUpdateCallbacks(callbacks);

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(callbacks, onListenerAddOrUpdate(absl::string_view("foo"), _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(std::string(ListenerFooYaml))));
  EXPECT_CALL(listener_foo->target_, initialize());
  server_init_mgr.initialize(server_init_watcher);

  // The new version is ready at once, so destroying the replaced version starts the workers.
  ListenerHandle* listener_foo_update = expectListenerCreate(false, true);
  Sequence notify_before_start;
  EXPECT_CALL(callbacks, onListenerAddOrUpdate(absl::string_view("foo"), _))
      .InSequence(notify_before_start);
  EXPECT_CALL(*worker_, start(_, _, _)).InSequence(notify_before_start);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(std::string(ListenerFooUpdateYaml))));
  EXPECT_TRUE(manager_->isWorkerStarted());
  EXPECT_CALL(*listener_foo_update, onDestroy());
}

TEST_P(ListenerManagerImplTest, OverrideListener) {
  InSequence s;

  time_system_.setSystemTime(std::chrono::milliseconds(1001001001001));
  auto* lds_api = new MockLdsApi();
  EXPECT_CALL(listener_factory_, createLdsApi_(_, _)).WillOnce(Return(lds_api));
  envoy::config::core::v3::ConfigSource lds_config;
  manager_->createLdsApi(lds_config, nullptr);

  // Add foo listener.
  const std::string listener_foo_yaml = R"EOF(
name: "foo"
address:
  socket_address:
    address: "127.0.0.1"
    port_value: 1234
filter_chains: {}
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml), "version1", true));
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  // Start workers and capture ListenerImpl.
  Network::ListenerConfig* listener_config = nullptr;
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _))
      .WillOnce([&listener_config](auto, Network::ListenerConfig& config, auto, Runtime::Loader&,
                                   Random::RandomGenerator&) -> void { listener_config = &config; })
      .RetiresOnSaturation();

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  EXPECT_EQ(0, server_.stats_store_.counter("listener_manager.listener_create_success").value());
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  // Update foo into warming.
  const std::string listener_foo_update1_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters:
  filter_chain_match:
    destination_port: 1234
  )EOF";

  ListenerHandle* listener_foo_update1 = expectListenerOverridden(false);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  auto* timer = new Event::MockTimer(dynamic_cast<Event::MockDispatcher*>(&server_.dispatcher()));
  EXPECT_CALL(*timer, enableTimer(_, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml)));
  EXPECT_EQ(1UL, manager_->listeners().size());

  worker_->callAddCompletion();
  checkStats(__LINE__, 1, 1, 0, 0, 1, 0, 1);

  EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
  timer->invokeCallback();
  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callDrainFilterChainsComplete();

  EXPECT_EQ(1UL, manager_->listeners().size());
  EXPECT_CALL(*listener_foo_update1, onDestroy());
  EXPECT_EQ(1, server_.stats_store_.counter("listener_manager.listener_create_success").value());
}

TEST_P(ListenerManagerImplTest, AddOrUpdateListener) {
  time_system_.setSystemTime(std::chrono::milliseconds(1001001001001));
  NiceMock<Matchers::MockStringMatcher> mock_matcher;
  ON_CALL(mock_matcher, match(_)).WillByDefault(Return(false));
  InSequence s;

  auto* lds_api = new MockLdsApi();
  EXPECT_CALL(listener_factory_, createLdsApi_(_, _)).WillOnce(Return(lds_api));
  envoy::config::core::v3::ConfigSource lds_config;
  manager_->createLdsApi(lds_config, nullptr);

  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return(""));
  checkConfigDump(R"EOF(
static_listeners:
)EOF");

  // Add foo listener.
  const std::string listener_foo_yaml = R"EOF(
name: "foo"
address:
  socket_address:
    address: "127.0.0.1"
    port_value: 1234
filter_chains: {}
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml), "version1", true));
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);
  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return("version1"));
  checkConfigDump(R"EOF(
version_info: version1
static_listeners:
dynamic_listeners:
  - name: foo
    warming_state:
      version_info: version1
      listener:
        "@type": type.googleapis.com/envoy.config.listener.v3.Listener
        name: foo
        address:
          socket_address:
            address: 127.0.0.1
            port_value: 1234
        filter_chains: {}
      last_updated:
        seconds: 1001001001
        nanos: 1000000
)EOF");
  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return("version1"));
  checkConfigDump(R"EOF(
version_info: version1
static_listeners:
dynamic_listeners:
)EOF",
                  mock_matcher);

  // Update duplicate should be a NOP.
  EXPECT_FALSE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  // Update foo listener.
  const std::string listener_foo_update1_yaml = R"EOF(
name: "foo"
address:
  socket_address:
    address: "127.0.0.1"
    port_value: 1234
filter_chains: {}
per_connection_buffer_limit_bytes: 10
  )EOF";

  time_system_.setSystemTime(std::chrono::milliseconds(2002002002002));

  ListenerHandle* listener_foo_update1 = expectListenerCreate(false, true);
  auto duplicated_socket = new NiceMock<Network::MockListenSocket>();
  EXPECT_CALL(*listener_factory_.socket_, duplicate())
      .WillOnce(Return(ByMove(std::unique_ptr<Network::Socket>(duplicated_socket))));
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_TRUE(
      addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml), "version2", true));
  checkStats(__LINE__, 1, 1, 0, 0, 1, 0, 0);
  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return("version2"));
  checkConfigDump(R"EOF(
version_info: version2
static_listeners:
dynamic_listeners:
  - name: foo
    warming_state:
      version_info: version2
      listener:
        "@type": type.googleapis.com/envoy.config.listener.v3.Listener
        name: foo
        address:
          socket_address:
            address: 127.0.0.1
            port_value: 1234
        filter_chains: {}
        per_connection_buffer_limit_bytes: 10
      last_updated:
        seconds: 2002002002
        nanos: 2000000
)EOF");
  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return("version2"));
  checkConfigDump(R"EOF(
version_info: version2
static_listeners:
dynamic_listeners:
)EOF",
                  mock_matcher);

  // Validate that workers_started stat is zero before calling startWorkers.ok()
  EXPECT_EQ(0, server_.stats_store_
                   .gauge("listener_manager.workers_started", Stats::Gauge::ImportMode::NeverImport)
                   .value());

  // Start workers.
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
  // Validate that workers_started stat is still zero before workers set the status via
  // completion callback.
  EXPECT_EQ(0, server_.stats_store_
                   .gauge("listener_manager.workers_started", Stats::Gauge::ImportMode::NeverImport)
                   .value());
  worker_->callAddCompletion();

  // Validate that workers_started stat is set to 1 after workers have responded with initialization
  // status.
  EXPECT_EQ(1, server_.stats_store_
                   .gauge("listener_manager.workers_started", Stats::Gauge::ImportMode::NeverImport)
                   .value());

  // Update duplicate should be a NOP.
  EXPECT_FALSE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml)));
  checkStats(__LINE__, 1, 1, 0, 0, 1, 0, 0);

  time_system_.setSystemTime(std::chrono::milliseconds(3003003003003));

  // Update foo. Should go into warming, have an immediate warming callback, and start immediate
  // removal.
  ListenerHandle* listener_foo_update2 = expectListenerCreate(false, true);
  EXPECT_CALL(*duplicated_socket, duplicate());
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_foo_update1->drain_manager_,
              startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml), "version3", true));
  worker_->callAddCompletion();
  checkStats(__LINE__, 1, 2, 0, 0, 1, 1, 0);
  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return("version3"));
  checkConfigDump(R"EOF(
version_info: version3
static_listeners:
dynamic_listeners:
  - name: foo
    active_state:
      version_info: version3
      listener:
        "@type": type.googleapis.com/envoy.config.listener.v3.Listener
        name: foo
        address:
          socket_address:
            address: 127.0.0.1
            port_value: 1234
        filter_chains: {}
      last_updated:
        seconds: 3003003003
        nanos: 3000000
    draining_state:
      version_info: version2
      listener:
        "@type": type.googleapis.com/envoy.config.listener.v3.Listener
        name: foo
        address:
          socket_address:
            address: 127.0.0.1
            port_value: 1234
        filter_chains: {}
        per_connection_buffer_limit_bytes: 10
      last_updated:
        seconds: 2002002002
        nanos: 2000000
)EOF");

  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return("version3"));
  checkConfigDump(R"EOF(
version_info: version3
static_listeners:
dynamic_listeners:
)EOF",
                  mock_matcher);

  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo_update1->drain_manager_->drain_sequence_completion_();
  checkStats(__LINE__, 1, 2, 0, 0, 1, 1, 0);
  EXPECT_CALL(*listener_foo_update1, onDestroy());
  worker_->callRemovalCompletion();
  checkStats(__LINE__, 1, 2, 0, 0, 1, 0, 0);

  time_system_.setSystemTime(std::chrono::milliseconds(4004004004004));

  // Add bar listener.
  const std::string listener_bar_yaml = R"EOF(
name: "bar"
address:
  socket_address:
    address: "127.0.0.1"
    port_value: 1235
filter_chains: {}
  )EOF";

  ListenerHandle* listener_bar = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_bar_yaml), "version4", true));
  EXPECT_EQ(2UL, manager_->listeners().size());
  worker_->callAddCompletion();
  checkStats(__LINE__, 2, 2, 0, 0, 2, 0, 0);

  time_system_.setSystemTime(std::chrono::milliseconds(5005005005005));

  // Add baz listener, this time requiring initializing.
  const std::string listener_baz_yaml = R"EOF(
name: "baz"
address:
  socket_address:
    address: "127.0.0.1"
    port_value: 1236
filter_chains: {}
  )EOF";

  ListenerHandle* listener_baz = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_baz->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_baz_yaml), "version5", true));
  EXPECT_EQ(2UL, manager_->listeners().size());
  checkStats(__LINE__, 3, 2, 0, 1, 2, 0, 0);
  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return("version5"));
  checkConfigDump(R"EOF(
version_info: version5
dynamic_listeners:
  - name: foo
    active_state:
      version_info: version3
      listener:
        "@type": type.googleapis.com/envoy.config.listener.v3.Listener
        name: foo
        address:
          socket_address:
            address: 127.0.0.1
            port_value: 1234
        filter_chains: {}
      last_updated:
        seconds: 3003003003
        nanos: 3000000
  - name: bar
    active_state:
      version_info: version4
      listener:
        "@type": type.googleapis.com/envoy.config.listener.v3.Listener
        name: bar
        address:
          socket_address:
            address: 127.0.0.1
            port_value: 1235
        filter_chains: {}
      last_updated:
        seconds: 4004004004
        nanos: 4000000
  - name: baz
    warming_state:
      version_info: version5
      listener:
        "@type": type.googleapis.com/envoy.config.listener.v3.Listener
        name: baz
        address:
          socket_address:
            address: 127.0.0.1
            port_value: 1236
        filter_chains: {}
      last_updated:
        seconds: 5005005005
        nanos: 5000000
)EOF");

  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return("version5"));
  checkConfigDump(R"EOF(
version_info: version5
static_listeners:
dynamic_listeners:
)EOF",
                  mock_matcher);

  // Update a duplicate baz that is currently warming.
  EXPECT_FALSE(addOrUpdateListener(parseListenerFromV3Yaml(listener_baz_yaml)));
  checkStats(__LINE__, 3, 2, 0, 1, 2, 0, 0);

  // Update baz while it is warming.
  const std::string listener_baz_update1_yaml = R"EOF(
name: baz
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1236
filter_chains:
- filters:
  - name: fake
  )EOF";

  ListenerHandle* listener_baz_update1 = expectListenerCreate(true, true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(*listener_baz, onDestroy()).WillOnce([listener_baz]() -> void {
    // Call the initialize callback during destruction like RDS will.
    listener_baz->target_.ready();
  });
  EXPECT_CALL(listener_baz_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_baz_update1_yaml)));
  EXPECT_EQ(2UL, manager_->listeners().size());
  checkStats(__LINE__, 3, 3, 0, 1, 2, 0, 0);

  // Finish initialization for baz which should make it active.
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_baz_update1->target_.ready();
  EXPECT_EQ(3UL, manager_->listeners().size());
  worker_->callAddCompletion();
  checkStats(__LINE__, 3, 3, 0, 0, 3, 0, 0);

  EXPECT_CALL(*listener_foo_update2, onDestroy());
  EXPECT_CALL(*listener_bar, onDestroy());
  EXPECT_CALL(*listener_baz_update1, onDestroy());
}

// An update that only serializes an Any payload differently should be a NOP.
TEST_P(ListenerManagerImplTest, UpdateWithReserializedAnyIsNoop) {
  InSequence s;

  envoy::config::listener::v3::Listener listener = parseListenerFromV3Yaml(R"EOF(
name: "foo"
address:
  socket_address:
    address: "127.0.0.1"
    port_value: 1234
filter_chains: {}
  )EOF");
  // The same struct with its two fields serialized in two orders.
  Protobuf::Any& any = (*listener.mutable_metadata()->mutable_typed_filter_metadata())["foo"];
  any.set_type_url("type.googleapis.com/google.protobuf.Struct");
  any.set_value(Base64::decode("CgsKA2NkZRIEGgJpagoLCgJhYhIFGgNmZ2g="));

  const auto serialized_config_hash = [this]() {
    return dynamic_cast<ListenerImpl&>(manager_->listeners().front().get()).serializedConfigHash();
  };

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_TRUE(addOrUpdateListener(listener));
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);
  EXPECT_EQ(HashUtil::xxHash64(MessageUtil::serializeDeterministically(listener)),
            serialized_config_hash());

  any.set_value(Base64::decode("CgsKAmFiEgUaA2ZnaAoLCgNjZGUSBBoCaWo="));
  EXPECT_FALSE(addOrUpdateListener(listener));
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);
  // The listener keeps the new bytes, so that the next push of them skips MessageUtil::hash().
  EXPECT_EQ(HashUtil::xxHash64(MessageUtil::serializeDeterministically(listener)),
            serialized_config_hash());

  EXPECT_CALL(*listener_foo, onDestroy());
}

TEST_P(ListenerManagerImplTest, UpdateActiveToWarmAndBack) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add and initialize foo listener.
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  checkStats(__LINE__, 1, 0, 0, 1, 0, 0, 0);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(1UL, manager_->listeners().size());
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  // Update foo into warming.
  const std::string listener_foo_update1_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
per_connection_buffer_limit_bytes: 999
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo_update1 = expectListenerCreate(true, true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml)));

  // Should be both active and warming now.
  EXPECT_EQ(1UL, manager_->listeners(ListenerManager::WARMING).size());
  EXPECT_EQ(1UL, manager_->listeners(ListenerManager::ACTIVE).size());
  checkStats(__LINE__, 1, 1, 0, 1, 1, 0, 0);

  // Pushing the warming config again keeps it warming.
  EXPECT_FALSE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml)));
  EXPECT_EQ(1UL, manager_->listeners(ListenerManager::WARMING).size());
  checkStats(__LINE__, 1, 1, 0, 1, 1, 0, 0);

  // Update foo back to original active, should cause the warming listener to be removed.
  EXPECT_CALL(*listener_foo_update1, onDestroy());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));

  checkStats(__LINE__, 1, 2, 0, 0, 1, 0, 0);
  EXPECT_EQ(0UL, manager_->listeners(ListenerManager::WARMING).size());
  EXPECT_EQ(1UL, manager_->listeners(ListenerManager::ACTIVE).size());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// A re-encoded push of the warming config keeps it warming, and a re-encoded push of the active
// config reverts to the active listener.
TEST_P(ListenerManagerImplTest, UpdateActiveToWarmAndBackWithReserializedAny) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  envoy::config::listener::v3::Listener listener_foo = parseListenerFromV3Yaml(R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF");
  // The same struct with its two fields serialized in two orders.
  const std::string struct_bytes = Base64::decode("CgsKA2NkZRIEGgJpagoLCgJhYhIFGgNmZ2g=");
  const std::string reordered_struct_bytes = Base64::decode("CgsKAmFiEgUaA2ZnaAoLCgNjZGUSBBoCaWo=");
  Protobuf::Any& any = (*listener_foo.mutable_metadata()->mutable_typed_filter_metadata())["foo"];
  any.set_type_url("type.googleapis.com/google.protobuf.Struct");
  any.set_value(struct_bytes);

  ListenerHandle* listener_foo_handle = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo_handle->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(listener_foo));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo_handle->target_.ready();
  worker_->callAddCompletion();
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  // Update foo into warming.
  envoy::config::listener::v3::Listener listener_foo_update1 = listener_foo;
  listener_foo_update1.mutable_per_connection_buffer_limit_bytes()->set_value(999);
  ListenerHandle* listener_foo_update1_handle = expectListenerCreate(true, true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(listener_foo_update1_handle->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(listener_foo_update1));
  checkStats(__LINE__, 1, 1, 0, 1, 1, 0, 0);

  // A re-encoded push of the warming config keeps it warming and keeps the new bytes.
  (*listener_foo_update1.mutable_metadata()->mutable_typed_filter_metadata())["foo"].set_value(
      reordered_struct_bytes);
  EXPECT_FALSE(addOrUpdateListener(listener_foo_update1));
  checkStats(__LINE__, 1, 1, 0, 1, 1, 0, 0);
  EXPECT_EQ(HashUtil::xxHash64(MessageUtil::serializeDeterministically(listener_foo_update1)),
            dynamic_cast<ListenerImpl&>(manager_->listeners(ListenerManager::WARMING).front().get())
                .serializedConfigHash());

  // A re-encoded push of the active config removes the warming listener.
  any.set_value(reordered_struct_bytes);
  EXPECT_CALL(*listener_foo_update1_handle, onDestroy());
  EXPECT_TRUE(addOrUpdateListener(listener_foo));
  checkStats(__LINE__, 1, 2, 0, 0, 1, 0, 0);
  EXPECT_EQ(0UL, manager_->listeners(ListenerManager::WARMING).size());

  EXPECT_CALL(*listener_foo_handle, onDestroy());
}

// A listener matches the stored serialized hash before MessageUtil::hash(), and a push of the
// warming listener's bytes skips the revert check. The test sets the stored hashes by hand, which
// no push does, so that a revert check that ran, or a MessageUtil::hash() that decided a check,
// would change the result.
TEST_P(ListenerManagerImplTest, SerializedConfigHashIsCheckedBeforeMessageHash) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  const envoy::config::listener::v3::Listener listener_foo = parseListenerFromV3Yaml(R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF");
  ListenerHandle* listener_foo_handle = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo_handle->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(listener_foo));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo_handle->target_.ready();
  worker_->callAddCompletion();

  envoy::config::listener::v3::Listener listener_foo_update1 = listener_foo;
  listener_foo_update1.mutable_per_connection_buffer_limit_bytes()->set_value(999);
  ListenerHandle* listener_foo_update1_handle = expectListenerCreate(true, true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(listener_foo_update1_handle->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(listener_foo_update1));
  checkStats(__LINE__, 1, 1, 0, 1, 1, 0, 0);

  auto& active =
      dynamic_cast<ListenerImpl&>(manager_->listeners(ListenerManager::ACTIVE).front().get());
  auto& warming =
      dynamic_cast<ListenerImpl&>(manager_->listeners(ListenerManager::WARMING).front().get());

  // A push of the warming bytes stays blocked even with the active listener set to match them.
  active.setSerializedConfigHash(warming.serializedConfigHash());
  EXPECT_FALSE(addOrUpdateListener(listener_foo_update1));
  checkStats(__LINE__, 1, 1, 0, 1, 1, 0, 0);

  // A push whose bytes match the hash set on the warming listener is blocked without
  // MessageUtil::hash(), which would find this config changed.
  envoy::config::listener::v3::Listener listener_foo_update2 = listener_foo;
  listener_foo_update2.mutable_per_connection_buffer_limit_bytes()->set_value(1000);
  warming.setSerializedConfigHash(
      HashUtil::xxHash64(MessageUtil::serializeDeterministically(listener_foo_update2)));
  EXPECT_FALSE(addOrUpdateListener(listener_foo_update2));
  checkStats(__LINE__, 1, 1, 0, 1, 1, 0, 0);

  // Pushing the active config still removes the warming listener.
  EXPECT_CALL(*listener_foo_update1_handle, onDestroy());
  EXPECT_TRUE(addOrUpdateListener(listener_foo));
  checkStats(__LINE__, 1, 2, 0, 0, 1, 0, 0);

  EXPECT_CALL(*listener_foo_handle, onDestroy());
}

TEST_P(ListenerManagerImplTest, UpdateListenerWithCompatibleAddresses) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add and initialize foo listener.
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
      address: 127.0.0.1
      port_value: 1234
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.2
      port_value: 4567
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0)).Times(2);
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  checkStats(__LINE__, 1, 0, 0, 1, 0, 0, 0);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(1UL, manager_->listeners().size());
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  // Update foo into warming.
  const std::string listener_foo_update1_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.2
    port_value: 4567
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.1
      port_value: 1234
per_connection_buffer_limit_bytes: 999
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo_update1 = expectListenerCreate(true, true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate()).Times(2);
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml)));

  // Should be both active and warming now.
  EXPECT_EQ(1UL, manager_->listeners(ListenerManager::WARMING).size());
  EXPECT_EQ(1UL, manager_->listeners(ListenerManager::ACTIVE).size());
  checkStats(__LINE__, 1, 1, 0, 1, 1, 0, 0);

  EXPECT_CALL(*listener_foo_update1, onDestroy());
  EXPECT_CALL(*listener_foo, onDestroy());
}

// The socket options update is only available when enable_reuse_port as true.
// Linux is the only platform allowing the enable_reuse_port as true.
#ifdef __linux__
TEST_P(ListenerManagerImplTest, UpdateListenerWithDifferentSocketOptions) {
  const std::string listener_origin = R"EOF(
name: foo
address:
  socket_address:
      address: 127.0.0.1
      port_value: 1234
enable_reuse_port: true
socket_options:
    - level: 1
      name: 9
      int_value: 1
filter_chains:
- filters: []
  )EOF";

  const std::string listener_updated = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
enable_reuse_port: true
socket_options:
    - level: 1
      name: 9
      int_value: 2
filter_chains:
- filters: []
  )EOF";
  testListenerUpdateWithSocketOptionsChange(listener_origin, listener_updated);
}
#endif

#ifdef __linux__
TEST_P(ListenerManagerImplTest, UpdateListenerWithDifferentSocketOptionsWithMultiAddresses) {
  const std::string listener_origin = R"EOF(
name: foo
address:
  socket_address:
      address: 127.0.0.1
      port_value: 1234
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.1
      port_value: 5678
  socket_options:
    socket_options:
    - level: 1
      name: 9
      int_value: 2
enable_reuse_port: true
socket_options:
    - level: 1
      name: 9
      int_value: 1
filter_chains:
- filters: []
  )EOF";

  const std::string listener_updated = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.1
      port_value: 5678
  socket_options:
    socket_options:
    - level: 1
      name: 9
      int_value: 3
enable_reuse_port: true
socket_options:
    - level: 1
      name: 9
      int_value: 1
filter_chains:
- filters: []
  )EOF";
  testListenerUpdateWithSocketOptionsChange(listener_origin, listener_updated, true);
}
#endif

// The socket options update is only available when enable_reuse_port as true.
// Linux is the only platform allowing the enable_reuse_port as true.
#ifdef __linux__
TEST_P(ListenerManagerImplTest, UpdateListenerWithDifferentNumberOfSocketOptions) {
  const std::string listener_origin = R"EOF(
name: foo
address:
  socket_address:
      address: 127.0.0.1
      port_value: 1234
enable_reuse_port: true
socket_options:
    - level: 1
      name: 9
      int_value: 1
filter_chains:
- filters: []
  )EOF";

  const std::string listener_updated = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
enable_reuse_port: true
filter_chains:
- filters: []
  )EOF";
  testListenerUpdateWithSocketOptionsChange(listener_origin, listener_updated);
}
#endif

// The socket options update is only available when enable_reuse_port as true.
// Linux is the only platform allowing the enable_reuse_port as true.
#ifdef __linux__
TEST_P(ListenerManagerImplTest, UpdateListenerWithTransparentChange) {
  const std::string listener_origin = R"EOF(
name: foo
address:
  socket_address:
      address: 127.0.0.1
      port_value: 1234
enable_reuse_port: true
filter_chains:
- filters: []
  )EOF";

  const std::string listener_updated = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
enable_reuse_port: true
transparent: true
filter_chains:
- filters: []
  )EOF";
  testListenerUpdateWithSocketOptionsChange(listener_origin, listener_updated);
}
#endif

// The socket options update is only available when enable_reuse_port as true.
// Linux is the only platform allowing the enable_reuse_port as true.
#ifdef __linux__
TEST_P(ListenerManagerImplTest, UpdateListenerWithFreeBindChange) {
  const std::string listener_origin = R"EOF(
name: foo
address:
  socket_address:
      address: 127.0.0.1
      port_value: 1234
enable_reuse_port: true
filter_chains:
- filters: []
  )EOF";

  const std::string listener_updated = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
enable_reuse_port: true
freebind: true
filter_chains:
- filters: []
  )EOF";
  testListenerUpdateWithSocketOptionsChange(listener_origin, listener_updated);
}
#endif

// The socket options update is only available when enable_reuse_port as true.
// Linux is the only platform allowing the enable_reuse_port as true.
#ifdef __linux__
TEST_P(ListenerManagerImplTest, UpdateListenerWithTcpFastOpenQueueLengthChange) {
  const std::string listener_origin = R"EOF(
name: foo
address:
  socket_address:
      address: 127.0.0.1
      port_value: 1234
enable_reuse_port: true
tcp_fast_open_queue_length: 10
filter_chains:
- filters: []
  )EOF";

  const std::string listener_updated = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
enable_reuse_port: true
tcp_fast_open_queue_length: 20
filter_chains:
- filters: []
  )EOF";
  testListenerUpdateWithSocketOptionsChange(listener_origin, listener_updated);
}
#endif

TEST_P(ListenerManagerImplTest, AddListenerWithSameAddressButDifferentSocketOptions) {
  // Add and initialize foo listener.
  const std::string listener_origin = R"EOF(
name: foo
address:
  socket_address:
      address: 127.0.0.1
      port_value: 1234
socket_options:
    - level: 1
      name: 9
      int_value: 1
filter_chains:
- filters: []
  )EOF";

  // Add new listener bar with same address as foo, but with different socket options
  const std::string listener_updated = R"EOF(
name: bar
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
socket_options:
    - level: 1
      name: 9
      int_value: 2
filter_chains:
- filters: []
  )EOF";

  const std::string expected_error_message =
      "error adding listener: 'bar' has duplicate address '127.0.0.1:1234' as existing listener, "
      "to check if the listener has duplicated addresses with other listeners or "
      "'enable_reuse_port' is set to 'false' for the listener";
  testListenerUpdateWithSocketOptionsChangeRejected(listener_origin, listener_updated,
                                                    expected_error_message);
}

TEST_P(ListenerManagerImplTest, UpdateListenerWithCompatibleZeroPortAddresses) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add and initialize foo listener.
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 0
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.2
      port_value: 1234
- address:
    socket_address:
      address: 127.0.0.1
      port_value: 0
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0)).Times(3);
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  checkStats(__LINE__, 1, 0, 0, 1, 0, 0, 0);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(1UL, manager_->listeners().size());
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  // Update foo into warming.
  const std::string listener_foo_update1_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 0
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.2
      port_value: 1234
- address:
    socket_address:
      address: 127.0.0.1
      port_value: 0
per_connection_buffer_limit_bytes: 999
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo_update1 = expectListenerCreate(true, true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate()).Times(3);
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml)));

  // Should be both active and warming now.
  EXPECT_EQ(1UL, manager_->listeners(ListenerManager::WARMING).size());
  EXPECT_EQ(1UL, manager_->listeners(ListenerManager::ACTIVE).size());
  checkStats(__LINE__, 1, 1, 0, 1, 1, 0, 0);

  EXPECT_CALL(*listener_foo_update1, onDestroy());
  EXPECT_CALL(*listener_foo, onDestroy());
}

TEST_P(ListenerManagerImplTest, AddReusableDrainingListener) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add foo listener directly into active.
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  Network::Address::InstanceConstSharedPtr local_address(
      new Network::Address::Ipv4Instance("127.0.0.1", 1234));
  listener_factory_.socket_->connection_info_provider_->setLocalAddress(local_address);

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  worker_->callAddCompletion();
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  // Remove foo into draining.
  std::function<void()> stop_completion;
  EXPECT_CALL(*worker_, stopListener(_, _, _))
      .WillOnce([&stop_completion](Network::ListenerConfig&,
                                   const Network::ExtraShutdownListenerOptions&,
                                   std::function<void()> completion) -> void {
        ASSERT_TRUE(completion != nullptr);
        stop_completion = std::move(completion);
      });
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(manager_->removeListener("foo"));
  checkStats(__LINE__, 1, 0, 1, 0, 0, 1, 0);
  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo->drain_manager_->drain_sequence_completion_();
  checkStats(__LINE__, 1, 0, 1, 0, 0, 1, 0);

  // Add foo again.
  ListenerHandle* listener_foo2 = expectListenerCreate(false, true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  worker_->callAddCompletion();
  checkStats(__LINE__, 2, 0, 1, 0, 1, 1, 0);

  stop_completion();

  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callRemovalCompletion();
  checkStats(__LINE__, 2, 0, 1, 0, 1, 0, 0);

  EXPECT_CALL(*listener_foo2, onDestroy());
}

TEST_P(ListenerManagerImplTest, AddReusableDrainingListenerWithMultiAddresses) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add foo listener directly into active.
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.2
      port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0)).Times(2);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  worker_->callAddCompletion();
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  // Remove foo into draining.
  std::function<void()> stop_completion;
  EXPECT_CALL(*worker_, stopListener(_, _, _))
      .WillOnce([&stop_completion](Network::ListenerConfig&,
                                   const Network::ExtraShutdownListenerOptions&,
                                   std::function<void()> completion) -> void {
        ASSERT_TRUE(completion != nullptr);
        stop_completion = std::move(completion);
      });
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(manager_->removeListener("foo"));
  checkStats(__LINE__, 1, 0, 1, 0, 0, 1, 0);
  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo->drain_manager_->drain_sequence_completion_();
  checkStats(__LINE__, 1, 0, 1, 0, 0, 1, 0);

  // Add foo again.
  ListenerHandle* listener_foo2 = expectListenerCreate(false, true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate()).Times(2);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  worker_->callAddCompletion();
  checkStats(__LINE__, 2, 0, 1, 0, 1, 1, 0);

  stop_completion();

  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callRemovalCompletion();
  checkStats(__LINE__, 2, 0, 1, 0, 1, 0, 0);

  EXPECT_CALL(*listener_foo2, onDestroy());
}

TEST_P(ListenerManagerImplTest, AddClosedDrainingListener) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add foo listener directly into active.
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  Network::Address::InstanceConstSharedPtr local_address(
      new Network::Address::Ipv4Instance("127.0.0.1", 1234));
  listener_factory_.socket_->connection_info_provider_->setLocalAddress(local_address);

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  worker_->callAddCompletion();
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  // Remove foo into draining.
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_factory_.socket_, close());
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(manager_->removeListener("foo"));
  checkStats(__LINE__, 1, 0, 1, 0, 0, 1, 0);
  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo->drain_manager_->drain_sequence_completion_();
  checkStats(__LINE__, 1, 0, 1, 0, 0, 1, 0);

  // Add foo again. We should use the socket from draining.
  ListenerHandle* listener_foo2 = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  worker_->callAddCompletion();
  checkStats(__LINE__, 2, 0, 1, 0, 1, 1, 0);

  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callRemovalCompletion();
  checkStats(__LINE__, 2, 0, 1, 0, 1, 0, 0);

  EXPECT_CALL(*listener_foo2, onDestroy());
}

TEST_P(ListenerManagerImplTest, AddClosedDrainingListenerWithMultiAddresses) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add foo listener directly into active.
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.2
      port_value: 4567
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0)).Times(2);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  worker_->callAddCompletion();
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  // Remove foo into draining.
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_factory_.socket_, close()).Times(2);
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(manager_->removeListener("foo"));
  checkStats(__LINE__, 1, 0, 1, 0, 0, 1, 0);
  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo->drain_manager_->drain_sequence_completion_();
  checkStats(__LINE__, 1, 0, 1, 0, 0, 1, 0);

  ListenerHandle* listener_foo2 = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0)).Times(2);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  worker_->callAddCompletion();
  checkStats(__LINE__, 2, 0, 1, 0, 1, 1, 0);

  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callRemovalCompletion();
  checkStats(__LINE__, 2, 0, 1, 0, 1, 0, 0);

  EXPECT_CALL(*listener_foo2, onDestroy());
}

TEST_P(ListenerManagerImplTest, BindToPortEqualToFalse) {
  InSequence s;
  auto mock_interface = std::make_unique<Network::MockSocketInterface>(
      std::vector<Network::Address::IpVersion>{Network::Address::IpVersion::v4});
  StackedScopedInjectableLoaderForTest<Network::SocketInterface> new_interface(
      std::move(mock_interface));

  ProdListenerComponentFactory real_listener_factory(server_);
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
bind_to_port: false
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::NoBind, _, 0))
      .WillOnce([this, &real_listener_factory](
                    const Network::Address::InstanceConstSharedPtr& address,
                    Network::Socket::Type socket_type,
                    const Network::Socket::OptionsSharedPtr& options,
                    ListenerComponentFactory::BindType bind_type,
                    const Network::SocketCreationOptions& creation_options, uint32_t worker_index) {
        // When bind_to_port is equal to false, the BSD socket is not created at main thread.
        EXPECT_CALL(os_sys_calls_, socket(AF_INET, _, 0)).Times(0);
        return real_listener_factory.createListenSocket(address, socket_type, options, bind_type,
                                                        creation_options, worker_index);
      });
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
}

TEST_P(ListenerManagerImplTest, UpdateBindToPortEqualToFalse) {
  InSequence s;
  auto mock_interface = std::make_unique<Network::MockSocketInterface>(
      std::vector<Network::Address::IpVersion>{Network::Address::IpVersion::v4});
  StackedScopedInjectableLoaderForTest<Network::SocketInterface> new_interface(
      std::move(mock_interface));

  ProdListenerComponentFactory real_listener_factory(server_);
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
bind_to_port: false
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::NoBind, _, 0))
      .WillOnce([this, &real_listener_factory](
                    const Network::Address::InstanceConstSharedPtr& address,
                    Network::Socket::Type socket_type,
                    const Network::Socket::OptionsSharedPtr& options,
                    ListenerComponentFactory::BindType bind_type,
                    const Network::SocketCreationOptions& creation_options, uint32_t worker_index) {
        // When bind_to_port is equal to false, the BSD socket is not created at main thread.
        EXPECT_CALL(os_sys_calls_, socket(AF_INET, _, 0)).Times(0);
        return real_listener_factory.createListenSocket(address, socket_type, options, bind_type,
                                                        creation_options, worker_index);
      });
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));

  worker_->callAddCompletion();

  EXPECT_CALL(*listener_foo->drain_manager_, drainClose(Network::DrainDirection::All))
      .WillOnce(Return(false));
  EXPECT_CALL(server_.drain_manager_, drainClose(Network::DrainDirection::All))
      .WillOnce(Return(false));
  EXPECT_FALSE(listener_foo->context_->drainDecision().drainClose(Network::DrainDirection::All));

  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));

  EXPECT_TRUE(manager_->removeListener("foo"));

  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo->drain_manager_->drain_sequence_completion_();

  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callRemovalCompletion();
}

TEST_P(ListenerManagerImplTest, DEPRECATED_FEATURE_TEST(DeprecatedBindToPortEqualToFalse)) {
  InSequence s;
  ProdListenerComponentFactory real_listener_factory(server_);
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
deprecated_v1:
    bind_to_port: false
filter_chains:
- filters: []
  )EOF";

  auto syscall_result = os_sys_calls_actual_.socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_TRUE(SOCKET_VALID(syscall_result.return_value_));

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::NoBind, _, 0))
      .WillOnce([this, &syscall_result, &real_listener_factory](
                    const Network::Address::InstanceConstSharedPtr& address,
                    Network::Socket::Type socket_type,
                    const Network::Socket::OptionsSharedPtr& options,
                    ListenerComponentFactory::BindType bind_type,
                    const Network::SocketCreationOptions& creation_options, uint32_t worker_index) {
        EXPECT_CALL(server_, hotRestart).Times(0);
        // When bind_to_port is equal to false, create socket fd directly, and do not get socket
        // fd through hot restart.
        ON_CALL(os_sys_calls_, socket(AF_INET, _, 0)).WillByDefault(Return(syscall_result));
        return real_listener_factory.createListenSocket(address, socket_type, options, bind_type,
                                                        creation_options, worker_index);
      });
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
}

TEST_P(ListenerManagerImplTest, ReusePortEqualToTrue) {
  InSequence s;
  ProdListenerComponentFactory real_listener_factory(server_);
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 0
filter_chains:
- filters: []
  )EOF";

  auto syscall_result = os_sys_calls_actual_.socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_TRUE(SOCKET_VALID(syscall_result.return_value_));

  // On Windows if the socket has not been bound to an address with bind
  // the call to getsockname fails with `WSAEINVAL`. To avoid that we make sure
  // that the bind system actually happens and it does not get mocked.
  ON_CALL(os_sys_calls_, bind(_, _, _))
      .WillByDefault(
          [&](os_fd_t sockfd, const sockaddr* addr, socklen_t addrlen) -> Api::SysCallIntResult {
            Api::SysCallIntResult result = os_sys_calls_actual_.bind(sockfd, addr, addrlen);
            ASSERT(result.return_value_ >= 0);
            return result;
          });
  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0))
      .WillOnce([this, &syscall_result, &real_listener_factory](
                    const Network::Address::InstanceConstSharedPtr& address,
                    Network::Socket::Type socket_type,
                    const Network::Socket::OptionsSharedPtr& options,
                    ListenerComponentFactory::BindType bind_type,
                    const Network::SocketCreationOptions& creation_options, uint32_t worker_index) {
        ON_CALL(os_sys_calls_, socket(AF_INET, _, 0)).WillByDefault(Return(syscall_result));
        return real_listener_factory.createListenSocket(address, socket_type, options, bind_type,
                                                        creation_options, worker_index);
      });
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
}

TEST_P(ListenerManagerImplTest, NotSupportedDatagramUds) {
  ProdListenerComponentFactory real_listener_factory(server_);
  EXPECT_EQ(real_listener_factory
                .createListenSocket(*Network::Address::PipeInstance::create("/foo"),
                                    Network::Socket::Type::Datagram, nullptr, default_bind_type, {},
                                    0)
                .status()
                .message(),
            "socket type SocketType::Datagram not supported for pipes");
}

TEST_P(ListenerManagerImplTest, CantListen) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml));

  EXPECT_CALL(*listener_factory_.socket_->io_handle_, listen(_))
      .WillOnce(Return(Api::SysCallIntResult{-1, 100}));
  EXPECT_CALL(*listener_foo, onDestroy());
  listener_foo->target_.ready();

  EXPECT_EQ(
      1UL,
      server_.stats_store_.counterFromString("listener_manager.listener_create_failure").value());
}

TEST_P(ListenerManagerImplTest, CantBindSocket) {
  time_system_.setSystemTime(std::chrono::milliseconds(1001001001001));
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
enable_reuse_port: false
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::NoReusePort, _, 0))
      .WillOnce(Throw(EnvoyException("can't bind")));
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_THROW(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)), EnvoyException);
  EXPECT_EQ(
      1UL,
      server_.stats_store_.counterFromString("listener_manager.listener_create_failure").value());
  checkConfigDump(R"EOF(
dynamic_listeners:
  - name: foo
    error_state:
      failed_configuration:
        "@type": type.googleapis.com/envoy.config.listener.v3.Listener
        name: foo
        address:
          socket_address:
            address: 127.0.0.1
            port_value: 1234
        enable_reuse_port: false
        filter_chains:
          - {}
      last_update_attempt:
        seconds: 1001001001
        nanos: 1000000
      details: can't bind
)EOF");

  ListenerManager::FailureStates empty_failure_state;
  // Fake a new update, just to sanity check the clearing code.
  manager_->beginListenerUpdate();
  manager_->endListenerUpdate(std::move(empty_failure_state));

  checkConfigDump(R"EOF(
dynamic_listeners:
)EOF");
}

// A listener that updates or is removed after a failed update drops the error state, also without
// an LDS update.
TEST_P(ListenerManagerImplTest, UpdateOrRemovalAfterFailureClearsTheErrorState) {
  time_system_.setSystemTime(std::chrono::milliseconds(1001001001001));
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
enable_reuse_port: false
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::NoReusePort, _, 0))
      .WillOnce(Throw(EnvoyException("can't bind")));
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_THROW(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)), EnvoyException);

  ListenerHandle* listener_foo_retry = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::NoReusePort, _, 0));
  EXPECT_CALL(listener_foo_retry->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  const std::string warming_foo_dump = R"EOF(
dynamic_listeners:
  - name: foo
    warming_state:
      listener:
        "@type": type.googleapis.com/envoy.config.listener.v3.Listener
        name: foo
        address:
          socket_address:
            address: 127.0.0.1
            port_value: 1234
        enable_reuse_port: false
        filter_chains:
          - {}
      last_updated:
        seconds: 1001001001
        nanos: 1000000
)EOF";
  checkConfigDump(warming_foo_dump);

  const std::string listener_foo_new_port_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1235
enable_reuse_port: false
filter_chains:
- filters: []
  )EOF";
  // An update that finds the listener unchanged drops the error state too.
  ListenerHandle* listener_foo_new_port = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::NoReusePort, _, 0))
      .WillOnce(Throw(EnvoyException("can't bind")));
  EXPECT_CALL(*listener_foo_new_port, onDestroy());
  EXPECT_THROW(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_new_port_yaml)),
               EnvoyException);
  EXPECT_FALSE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  checkConfigDump(warming_foo_dump);

  ListenerHandle* listener_foo_new_port_again = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::NoReusePort, _, 0))
      .WillOnce(Throw(EnvoyException("can't bind")));
  EXPECT_CALL(*listener_foo_new_port_again, onDestroy());
  EXPECT_THROW(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_new_port_yaml)),
               EnvoyException);
  // A listen failure removes the listener and keeps the error state, and a removal of the name
  // drops it.
  EXPECT_CALL(*listener_factory_.socket_->io_handle_, listen(_))
      .WillOnce(Return(Api::SysCallIntResult{-1, 100}));
  EXPECT_CALL(*listener_foo_retry, onDestroy());
  listener_foo_retry->target_.ready();
  checkConfigDump(R"EOF(
dynamic_listeners:
  - name: foo
    error_state:
      failed_configuration:
        "@type": type.googleapis.com/envoy.config.listener.v3.Listener
        name: foo
        address:
          socket_address:
            address: 127.0.0.1
            port_value: 1235
        enable_reuse_port: false
        filter_chains:
          - {}
      last_update_attempt:
        seconds: 1001001001
        nanos: 1000000
      details: can't bind
)EOF");
  EXPECT_FALSE(manager_->removeListener("foo"));
  checkConfigDump(R"EOF(
dynamic_listeners:
)EOF");
}

// Verify that errors tracked on endListenerUpdate show up in the config dump/
TEST_P(ListenerManagerImplTest, ConfigDumpWithExternalError) {
  time_system_.setSystemTime(std::chrono::milliseconds(1001001001001));
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Make sure the config dump is empty by default.
  ListenerManager::FailureStates empty_failure_state;
  manager_->beginListenerUpdate();
  manager_->endListenerUpdate(std::move(empty_failure_state));
  checkConfigDump(R"EOF(
dynamic_listeners:
)EOF");

  // Now have an external update with errors and make sure it gets dumped.
  ListenerManager::FailureStates non_empty_failure_state;
  non_empty_failure_state.emplace_back(envoy::admin::v3::UpdateFailureState());
  auto& state = non_empty_failure_state.back();
  state.set_details("foo");
  manager_->beginListenerUpdate();
  manager_->endListenerUpdate(std::move(non_empty_failure_state));
  checkConfigDump(R"EOF(
dynamic_listeners:
  error_state:
    details: "foo"
)EOF");

  // And clear again.
  ListenerManager::FailureStates empty_failure_state2;
  manager_->beginListenerUpdate();
  manager_->endListenerUpdate(std::move(empty_failure_state2));
  checkConfigDump(R"EOF(
dynamic_listeners:
)EOF");
}

TEST_P(ListenerManagerImplTest, ListenerDraining) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  worker_->callAddCompletion();
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  EXPECT_CALL(*listener_foo->drain_manager_, drainClose(Network::DrainDirection::All))
      .WillOnce(Return(false));
  EXPECT_CALL(server_.drain_manager_, drainClose(Network::DrainDirection::All))
      .WillOnce(Return(false));
  EXPECT_FALSE(listener_foo->context_->drainDecision().drainClose(Network::DrainDirection::All));

  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(manager_->removeListener("foo"));
  checkStats(__LINE__, 1, 0, 1, 0, 0, 1, 0);

  // NOTE: || short circuit here prevents the server drain manager from getting called.
  EXPECT_CALL(*listener_foo->drain_manager_, drainClose(Network::DrainDirection::All))
      .WillOnce(Return(true));
  EXPECT_TRUE(listener_foo->context_->drainDecision().drainClose(Network::DrainDirection::All));

  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo->drain_manager_->drain_sequence_completion_();
  checkStats(__LINE__, 1, 0, 1, 0, 0, 1, 0);

  EXPECT_CALL(*listener_foo->drain_manager_, drainClose(Network::DrainDirection::All))
      .WillOnce(Return(false));
  EXPECT_CALL(server_.drain_manager_, drainClose(Network::DrainDirection::All))
      .WillOnce(Return(true));
  EXPECT_TRUE(listener_foo->context_->drainDecision().drainClose(Network::DrainDirection::All));

  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callRemovalCompletion();
  EXPECT_EQ(0UL, manager_->listeners().size());
  checkStats(__LINE__, 1, 0, 1, 0, 0, 0, 0);
}

// A listener drain propagates the configured drain strategy, so its connections ramp up over the
// drain window like a server drain does.
TEST_P(ListenerManagerImplTest, DrainListenerUsesConfiguredDrainStrategy) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  worker_->callAddCompletion();

  ON_CALL(server_.options_, drainStrategy()).WillByDefault(Return(Server::DrainStrategy::Gradual));
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  Network::ConnectionDrainEvent captured;
  EXPECT_CALL(*worker_, onListenerDrain(_, _))
      .WillOnce([&captured](uint64_t, Network::ConnectionDrainEvent event) { captured = event; });
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(manager_->removeListener("foo"));
  EXPECT_EQ(Server::DrainStrategy::Gradual, captured.strategy);

  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo->drain_manager_->drain_sequence_completion_();

  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callRemovalCompletion();
}

// Verify ListenerManagerImpl::drainListener fans out worker_->onListenerDrain at the start
// of the drain sequence, before connections are closed.
TEST_P(ListenerManagerImplTest, DrainListenerFansOutToWorker) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  worker_->callAddCompletion();

  // ListenerManagerImpl::drainListener orders: stopListener, worker->onListenerDrain, then
  // drain_manager->startDrainSequence. Override the AnyNumber() default from SetUp() so we
  // assert worker->onListenerDrain is invoked exactly once.
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*worker_, onListenerDrain(_, _));
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(manager_->removeListener("foo"));

  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo->drain_manager_->drain_sequence_completion_();

  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callRemovalCompletion();
}

// Verify that onServerDrainStart (server-wide/admin drain) notifies connections via the worker's
// onListenerDrain, and honors direction: an InboundOnly drain only notifies inbound listeners.
TEST_P(ListenerManagerImplTest, OnServerDrainStartHonorsDirection) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  const std::string inbound_yaml = R"EOF(
name: inbound
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";
  ListenerHandle* inbound = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(inbound_yaml)));
  worker_->callAddCompletion();

  const std::string outbound_yaml = R"EOF(
name: outbound
traffic_direction: OUTBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1235
filter_chains:
- filters: []
  )EOF";
  ListenerHandle* outbound = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(outbound_yaml)));
  worker_->callAddCompletion();

  // An All drain notifies both listeners (override the AnyNumber() default from SetUp()).
  EXPECT_CALL(*worker_, onListenerDrain(_, _)).Times(2);
  manager_->onServerDrainStart(Network::DrainDirection::All, Network::ConnectionDrainEvent{});

  // An InboundOnly drain notifies only the single inbound listener.
  EXPECT_CALL(*worker_, onListenerDrain(_, _));
  manager_->onServerDrainStart(Network::DrainDirection::InboundOnly,
                               Network::ConnectionDrainEvent{});

  EXPECT_CALL(*inbound, onDestroy());
  EXPECT_CALL(*outbound, onDestroy());
}

// A server-wide drain notifies only active listeners. Listeners that are already draining are
// deliberately skipped, because drainListener() has already notified all of their connections with
// an earlier (and therefore further advanced) drain event. See
// ListenerManagerImpl::onServerDrainStart().
TEST_P(ListenerManagerImplTest, OnServerDrainStartSkipsDrainingListeners) {
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  const std::string listener_foo_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  worker_->callAddCompletion();

  // Remove the listener so it moves into the draining state. It stays owned by the worker until
  // its drain sequence completes.
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(manager_->removeListener("foo"));
  EXPECT_EQ(0UL, manager_->listeners().size());
  EXPECT_EQ(1UL, manager_->listeners(ListenerManager::ListenerState::DRAINING).size());

  // A server drain does not re-notify the draining listener: it is not in the active set, and its
  // connections were already notified by removeListener() above. Overrides the AnyNumber() default
  // from SetUp().
  EXPECT_CALL(*worker_, onListenerDrain(_, _)).Times(0);
  manager_->onServerDrainStart(Network::DrainDirection::All, Network::ConnectionDrainEvent{});

  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo->drain_manager_->drain_sequence_completion_();
  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callRemovalCompletion();
}

TEST_P(ListenerManagerImplTest, RemoveListener) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Remove an unknown listener.
  EXPECT_FALSE(manager_->removeListener("unknown"));

  // Add foo listener into warming.
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  EXPECT_EQ(0UL, manager_->listeners().size());
  checkStats(__LINE__, 1, 0, 0, 1, 0, 0, 0);

  // Remove foo.
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_TRUE(manager_->removeListener("foo"));
  EXPECT_EQ(0UL, manager_->listeners().size());
  checkStats(__LINE__, 1, 0, 1, 0, 0, 0, 0);

  // Add foo again and initialize it.
  listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  checkStats(__LINE__, 2, 0, 1, 1, 0, 0, 0);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(1UL, manager_->listeners().size());
  checkStats(__LINE__, 2, 0, 1, 0, 1, 0, 0);

  // Update foo into warming.
  const std::string listener_foo_update1_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
per_connection_buffer_limit_bytes: 999
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo_update1 = expectListenerCreate(true, true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml)));
  EXPECT_EQ(1UL, manager_->listeners().size());
  checkStats(__LINE__, 2, 1, 1, 1, 1, 0, 0);

  // Remove foo which should remove both warming and active.
  EXPECT_CALL(*listener_foo_update1, onDestroy());
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_factory_.socket_, close());
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(manager_->removeListener("foo"));
  checkStats(__LINE__, 2, 1, 2, 0, 0, 1, 0);
  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo->drain_manager_->drain_sequence_completion_();
  checkStats(__LINE__, 2, 1, 2, 0, 0, 1, 0);
  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callRemovalCompletion();
  EXPECT_EQ(0UL, manager_->listeners().size());
  checkStats(__LINE__, 2, 1, 2, 0, 0, 0, 0);
}

// Validates that StopListener functionality works correctly when only inbound listeners are
// stopped.
TEST_P(ListenerManagerImplTest, StopListeners) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add foo listener in inbound direction.
  const std::string listener_foo_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  auto foo_inbound_proto = parseListenerFromV3Yaml(listener_foo_yaml);
  EXPECT_TRUE(addOrUpdateListener(foo_inbound_proto));
  checkStats(__LINE__, 1, 0, 0, 1, 0, 0, 0);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(1UL, manager_->listeners().size());
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  // Add a listener in outbound direction.
  const std::string listener_foo_outbound_yaml = R"EOF(
name: foo_outbound
traffic_direction: OUTBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1239
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo_outbound = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo_outbound->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_outbound_yaml)));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo_outbound->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(2UL, manager_->listeners().size());

  // Validate that stop listener is only called once - for inbound listeners.
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_factory_.socket_, close());
  manager_->stopListeners(ListenerManager::StopListenersType::InboundOnly, {});
  EXPECT_EQ(1, server_.stats_store_.counterFromString("listener_manager.listener_stopped").value());

  // Validate that listener creation in outbound direction is allowed.
  const std::string listener_bar_outbound_yaml = R"EOF(
name: bar_outbound
traffic_direction: OUTBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1237
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_bar_outbound = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_bar_outbound_yaml)));
  EXPECT_EQ(3UL, manager_->listeners().size());
  worker_->callAddCompletion();

  // Validate that adding a listener in stopped listener's traffic direction is not allowed.
  const std::string listener_bar_yaml = R"EOF(
name: bar
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1235
filter_chains:
- filters: []
  )EOF";
  EXPECT_FALSE(addOrUpdateListener(parseListenerFromV3Yaml(listener_bar_yaml)));

  // Explicitly validate that in place filter chain update is not allowed.
  auto in_place_foo_inbound_proto = foo_inbound_proto;
  in_place_foo_inbound_proto.mutable_filter_chains(0)
      ->mutable_filter_chain_match()
      ->mutable_destination_port()
      ->set_value(9999);

  EXPECT_FALSE(addOrUpdateListener(in_place_foo_inbound_proto));
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_CALL(*listener_foo_outbound, onDestroy());
  EXPECT_CALL(*listener_bar_outbound, onDestroy());
}

// Validates that StopListener functionality works correctly when all listeners are stopped.
TEST_P(ListenerManagerImplTest, StopAllListeners) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add foo listener into warming.
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  checkStats(__LINE__, 1, 0, 0, 1, 0, 0, 0);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(1UL, manager_->listeners().size());
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_factory_.socket_, close());
  EXPECT_CALL(*listener_foo, onDestroy());
  manager_->stopListeners(ListenerManager::StopListenersType::All, {});
  EXPECT_EQ(1, server_.stats_store_.counterFromString("listener_manager.listener_stopped").value());

  // Validate that adding a listener is not allowed after all listeners are stopped.
  const std::string listener_bar_yaml = R"EOF(
name: bar
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1235
filter_chains:
- filters: []
  )EOF";
  EXPECT_FALSE(addOrUpdateListener(parseListenerFromV3Yaml(listener_bar_yaml)));
}

// Validates that the stopListeners() completion runs once, after every listener has stopped.
TEST_P(ListenerManagerImplTest, StopListenersCompletion) {
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";
  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();

  testing::MockFunction<void()> completion;
  std::function<void()> worker_stopped;
  EXPECT_CALL(*worker_, stopListener(_, _, _))
      .WillOnce(
          [&](auto&, auto&, std::function<void()> done) { worker_stopped = std::move(done); });
  manager_->stopListeners(ListenerManager::StopListenersType::All, {}, completion.AsStdFunction());
  EXPECT_CALL(completion, Call());
  EXPECT_CALL(*listener_factory_.socket_, close());
  worker_stopped();
  EXPECT_CALL(*listener_foo, onDestroy());
}

// Validate that stopping a warming listener, removes directly from warming listener list.
TEST_P(ListenerManagerImplTest, StopWarmingListener) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add foo listener into warming.
  const std::string listener_foo_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  checkStats(__LINE__, 1, 0, 0, 1, 0, 0, 0);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(1UL, manager_->listeners().size());
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  // Update foo into warming.
  const std::string listener_foo_update1_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
per_connection_buffer_limit_bytes: 999
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo_update1 = expectListenerCreate(true, true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml)));
  EXPECT_EQ(1UL, manager_->listeners().size());

  // Stop foo which should remove warming listener.
  EXPECT_CALL(*listener_foo_update1, onDestroy());
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_factory_.socket_, close());
  EXPECT_CALL(*listener_foo, onDestroy());
  manager_->stopListeners(ListenerManager::StopListenersType::InboundOnly, {});
  EXPECT_EQ(1, server_.stats_store_.counterFromString("listener_manager.listener_stopped").value());
}

TEST_P(ListenerManagerImplTest, StatsNameValidCharacterTest) {
  const std::string yaml = R"EOF(
address:
  socket_address:
    address: "::1"
    port_value: 10000
filter_chains:
- filters: []
  )EOF";

  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  manager_->listeners().front().get().listenerScope().counterFromString("foo").inc();

  EXPECT_EQ(1UL, server_.stats_store_.counterFromString("listener.[__1]_10000.foo").value());
}

TEST_P(ListenerManagerImplTest, ListenerStatPrefix) {
  const std::string yaml = R"EOF(
stat_prefix: test_prefix
address:
  socket_address:
    address: "::1"
    port_value: 10000
filter_chains:
- filters: []
  )EOF";

  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  manager_->listeners().front().get().listenerScope().counterFromString("foo").inc();

  EXPECT_EQ(1UL, server_.stats_store_.counterFromString("listener.test_prefix.foo").value());
}

// Listener without stats matcher metadata: all stats are created normally.
TEST_P(ListenerManagerImplTest, StatsMatcherNoMetadata) {
  const std::string yaml = R"EOF(
stat_prefix: test_prefix
address:
  socket_address:
    address: "::1"
    port_value: 10000
filter_chains:
- filters: []
  )EOF";

  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  auto& scope = manager_->listeners().front().get().listenerScope();

  // Without a stats matcher, any stat name is accepted.
  EXPECT_NE("", scope.counterFromString("foo").name());
  EXPECT_NE("", scope.counterFromString("bar").name());
}

// Listener has metadata but no stats matcher, this should be rejected.
TEST_P(ListenerManagerImplTest, StatsMatcherMetadataButNoMatcher) {
  const std::string yaml = R"EOF(
stat_prefix: test_prefix
address:
  socket_address:
    address: "::1"
    port_value: 10000
metadata:
  typed_filter_metadata:
    envoy.stats_matcher:
      "@type": type.googleapis.com/google.protobuf.Struct
      value:
        fields:
          foo:
            string_value: "bar"
filter_chains:
- filters: []
  )EOF";

  EXPECT_THROW(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException);
}

// Invalid stats matcher configuration will be rejected.
TEST_P(ListenerManagerImplTest, StatsMatcherInvalidConfig) {
  const std::string yaml = R"EOF(
stat_prefix: test_prefix
address:
  socket_address:
    address: "::1"
    port_value: 10000
stats_matcher:
  exclusion_list:
    patterns: []
filter_chains:
- filters: []
  )EOF";

  // PGV will throw an exception if the config is invalid.
  EXPECT_THROW(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException);
}

// Listener with reject_all stats matcher: no stats are created.
TEST_P(ListenerManagerImplTest, StatsMatcherRejectAll) {
  const std::string yaml = R"EOF(
stat_prefix: test_prefix
address:
  socket_address:
    address: "::1"
    port_value: 10000
stats_matcher:
  reject_all: true
filter_chains:
- filters: []
  )EOF";

  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  auto& scope = manager_->listeners().front().get().listenerScope();

  // With reject_all, no stats are created for this listener.
  EXPECT_EQ("", scope.counterFromString("foo").name());
  EXPECT_EQ("", scope.counterFromString("bar").name());
}

// Listener with inclusion list: only stats matching the prefix are created.
TEST_P(ListenerManagerImplTest, StatsMatcherInclusionList) {
  const std::string yaml = R"EOF(
stat_prefix: test_prefix
address:
  socket_address:
    address: "::1"
    port_value: 10000
stats_matcher:
  inclusion_list:
    patterns:
      - prefix: "listener.test_prefix.foo"
filter_chains:
- filters: []
  )EOF";

  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  auto& scope = manager_->listeners().front().get().listenerScope();

  // "listener.test_prefix.foo" matches the inclusion prefix — accepted.
  EXPECT_NE("", scope.counterFromString("foo").name());
  // "listener.test_prefix.bar" does not match the inclusion prefix — rejected.
  EXPECT_EQ("", scope.counterFromString("bar").name());
}

// Listener with exclusion list: stats matching the prefix are not created.
TEST_P(ListenerManagerImplTest, StatsMatcherExclusionList) {
  const std::string yaml = R"EOF(
stat_prefix: test_prefix
address:
  socket_address:
    address: "::1"
    port_value: 10000
stats_matcher:
  exclusion_list:
    patterns:
      - prefix: "listener.test_prefix.bar"
filter_chains:
- filters: []
  )EOF";

  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  auto& scope = manager_->listeners().front().get().listenerScope();

  // "listener.test_prefix.foo" does not match the exclusion prefix — accepted.
  EXPECT_NE("", scope.counterFromString("foo").name());
  // "listener.test_prefix.bar" matches the exclusion prefix — rejected.
  EXPECT_EQ("", scope.counterFromString("bar").name());
}

TEST_P(ListenerManagerImplTest, DuplicateAddressDontBind) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add foo listener into warming.
  const std::string listener_foo_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 0.0.0.0
    port_value: 1234
bind_to_port: false
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::NoBind, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));

  // Add bar with same non-binding address. Should fail.
  const std::string listener_bar_yaml = R"EOF(
name: bar
address:
  socket_address:
    address: 0.0.0.0
    port_value: 1234
bind_to_port: false
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_bar = expectListenerCreate(true, true);
  EXPECT_CALL(*listener_bar, onDestroy());
  EXPECT_THROW_WITH_MESSAGE(
      addOrUpdateListener(parseListenerFromV3Yaml(listener_bar_yaml)), EnvoyException,
      "error adding listener: 'bar' has duplicate address '0.0.0.0:1234' as existing listener, to "
      "check if the listener has duplicated addresses with other listeners or 'enable_reuse_port' "
      "is set to 'false' for the listener");

  // Move foo to active and then try to add again. This should still fail.
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();

  listener_bar = expectListenerCreate(true, true);
  EXPECT_CALL(*listener_bar, onDestroy());
  EXPECT_THROW_WITH_MESSAGE(
      addOrUpdateListener(parseListenerFromV3Yaml(listener_bar_yaml)), EnvoyException,
      "error adding listener: 'bar' has duplicate address '0.0.0.0:1234' as existing listener, to "
      "check if the listener has duplicated addresses with other listeners or 'enable_reuse_port' "
      "is set to 'false' for the listener");

  EXPECT_CALL(*listener_foo, onDestroy());
}

TEST_P(ListenerManagerImplTest, EarlyShutdown) {
  // If stopWorkers is called before the workers are started, it should be a no-op: they should be
  // neither started nor stopped.
  EXPECT_CALL(*worker_, start(_, _, _)).Times(0);
  EXPECT_CALL(*worker_, stop()).Times(0);
  manager_->stopWorkers();
}

TEST_P(ListenerManagerImplWithRealFiltersTest, SingleFilterChainWithDestinationPortMatch) {
  std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        destination_port: 8080
      name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
  )EOF",
                                                 Network::Address::IpVersion::v4);
  if (use_matcher_) {
    yaml = yaml + R"EOF(
    filter_chain_matcher:
      matcher_tree:
        input:
          name: port
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DestinationPortInput
        exact_match_map:
          map:
            "8080":
              action:
                name: foo
                typed_config:
                  "@type": type.googleapis.com/google.protobuf.StringValue
                  value: foo
    )EOF";
  }

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // IPv4 client connects to unknown port - no match.
  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "8.8.8.8", 111);
  EXPECT_EQ(filter_chain, nullptr);

  // IPv4 client connects to valid port - using 1st filter chain.
  filter_chain = findFilterChain(8080, "127.0.0.1", "", "tls", {}, "8.8.8.8", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  auto transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  auto ssl_socket =
      dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");

  // UDS client - no match.
  filter_chain = findFilterChain(0, "/tmp/test.sock", "", "tls", {}, "/tmp/test.sock", 111);
  EXPECT_EQ(filter_chain, nullptr);
}

TEST_P(ListenerManagerImplWithRealFiltersTest, SingleFilterChainWithDirectSourceIPMatch) {
  std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        direct_source_prefix_ranges: { address_prefix: 127.0.0.0, prefix_len: 8 }
      name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
  )EOF",
                                                 Network::Address::IpVersion::v4);
  if (use_matcher_) {
    yaml = yaml + R"EOF(
    filter_chain_matcher:
      matcher_tree:
        input:
          name: ip
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DirectSourceIPInput
        custom_match:
          name: ip-matcher
          typed_config:
            "@type": type.googleapis.com/xds.type.matcher.v3.IPMatcher
            range_matchers:
            - ranges:
              - address_prefix: 127.0.0.0
                prefix_len: 8
              on_match:
                action:
                  name: foo
                  typed_config:
                    "@type": type.googleapis.com/google.protobuf.StringValue
                    value: foo
    )EOF";
  }

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // IPv4 client connects to unknown IP - no match.
  auto filter_chain = findFilterChain(1234, "1.2.3.4", "", "tls", {}, "8.8.8.8", 111, "1.2.3.4");
  EXPECT_EQ(filter_chain, nullptr);

  // IPv4 client connects to valid IP - using 1st filter chain.
  filter_chain = findFilterChain(1234, "1.2.3.4", "", "tls", {}, "8.8.8.8", 111, "127.0.0.1");
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  auto transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  auto ssl_socket =
      dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");

  // UDS client - no match.
  filter_chain = findFilterChain(0, "/tmp/test.sock", "", "tls", {}, "/tmp/test.sock", 111);
  EXPECT_EQ(filter_chain, nullptr);
}

TEST_P(ListenerManagerImplWithRealFiltersTest, SingleFilterChainWithDestinationIPMatch) {
  std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        prefix_ranges: { address_prefix: 127.0.0.0, prefix_len: 8 }
      name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
  )EOF",
                                                 Network::Address::IpVersion::v4);
  if (use_matcher_) {
    yaml = yaml + R"EOF(
    filter_chain_matcher:
      matcher_tree:
        input:
          name: ip
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DestinationIPInput
        custom_match:
          name: ip-matcher
          typed_config:
            "@type": type.googleapis.com/xds.type.matcher.v3.IPMatcher
            range_matchers:
            - ranges:
              - address_prefix: 127.0.0.0
                prefix_len: 8
              on_match:
                action:
                  name: foo
                  typed_config:
                    "@type": type.googleapis.com/google.protobuf.StringValue
                    value: foo
    )EOF";
  }

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // IPv4 client connects to unknown IP - no match.
  auto filter_chain = findFilterChain(1234, "1.2.3.4", "", "tls", {}, "8.8.8.8", 111);
  EXPECT_EQ(filter_chain, nullptr);

  // IPv4 client connects to valid IP - using 1st filter chain.
  filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "8.8.8.8", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  auto transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  auto ssl_socket =
      dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");

  // UDS client - no match.
  filter_chain = findFilterChain(0, "/tmp/test.sock", "", "tls", {}, "/tmp/test.sock", 111);
  EXPECT_EQ(filter_chain, nullptr);
}

TEST_P(ListenerManagerImplWithRealFiltersTest,
       SingleFilterChainWithDestinationIPMatchWithIPSanCerts) {
  std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        prefix_ranges: { address_prefix: 127.0.0.0, prefix_len: 8 }
      name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_ip_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_ip_key.pem" }
  )EOF",
                                                 Network::Address::IpVersion::v4);
  if (use_matcher_) {
    yaml = yaml + R"EOF(
    filter_chain_matcher:
      matcher_tree:
        input:
          name: ip
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DestinationIPInput
        custom_match:
          name: ip-matcher
          typed_config:
            "@type": type.googleapis.com/xds.type.matcher.v3.IPMatcher
            range_matchers:
            - ranges:
              - address_prefix: 127.0.0.0
                prefix_len: 8
              on_match:
                action:
                  name: foo
                  typed_config:
                    "@type": type.googleapis.com/google.protobuf.StringValue
                    value: foo
    )EOF";
  }

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // IPv4 client connects to unknown IP - no match.
  auto filter_chain = findFilterChain(1234, "1.2.3.4", "", "tls", {}, "8.8.8.8", 111);
  EXPECT_EQ(filter_chain, nullptr);

  // IPv4 client connects to valid IP - using 1st filter chain.
  filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "8.8.8.8", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  auto transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  auto ssl_socket =
      dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto local_ip_sans = ssl_socket->ssl()->ipSansLocalCertificate();
  EXPECT_EQ(local_ip_sans.size(), 1);
  EXPECT_EQ(local_ip_sans.front(), "1.1.1.1");

  // Assert twice to ensure a cached value is returned and still valid.
  local_ip_sans = ssl_socket->ssl()->ipSansLocalCertificate();
  EXPECT_EQ(local_ip_sans.size(), 1);
  EXPECT_EQ(local_ip_sans.front(), "1.1.1.1");

  // UDS client - no match.
  filter_chain = findFilterChain(0, "/tmp/test.sock", "", "tls", {}, "/tmp/test.sock", 111);
  EXPECT_EQ(filter_chain, nullptr);
}

TEST_P(ListenerManagerImplWithRealFiltersTest, SingleFilterChainWithServerNamesMatch) {
  std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        server_names: "server1.example.com"
      name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
  )EOF",
                                                 Network::Address::IpVersion::v4);
  if (use_matcher_) {
    yaml = yaml + R"EOF(
    filter_chain_matcher:
      matcher_tree:
        input:
          name: ip
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.ServerNameInput
        exact_match_map:
          map:
            "server1.example.com":
              action:
                name: foo
                typed_config:
                  "@type": type.googleapis.com/google.protobuf.StringValue
                  value: foo
    )EOF";
  }

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // TLS client without SNI - no match.
  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "8.8.8.8", 111);
  EXPECT_EQ(filter_chain, nullptr);

  // TLS client without matching SNI - no match.
  filter_chain = findFilterChain(1234, "127.0.0.1", "www.example.com", "tls", {}, "8.8.8.8", 111);
  EXPECT_EQ(filter_chain, nullptr);

  // TLS client with matching SNI - using 1st filter chain.
  filter_chain =
      findFilterChain(1234, "127.0.0.1", "server1.example.com", "tls", {}, "8.8.8.8", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  auto transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  auto ssl_socket =
      dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");

  // Assert twice to ensure a cached value is returned and still valid.
  server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, SingleFilterChainWithTransportProtocolMatch) {
  std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        transport_protocol: "tls"
      name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
  )EOF",
                                                 Network::Address::IpVersion::v4);
  if (use_matcher_) {
    yaml = yaml + R"EOF(
    filter_chain_matcher:
      matcher_tree:
        input:
          name: transport
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.TransportProtocolInput
        exact_match_map:
          map:
            "tls":
              action:
                name: foo
                typed_config:
                  "@type": type.googleapis.com/google.protobuf.StringValue
                  value: foo
    )EOF";
  }

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // TCP client - no match.
  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "raw_buffer", {}, "8.8.8.8", 111);
  EXPECT_EQ(filter_chain, nullptr);

  // TLS client - using 1st filter chain.
  filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "8.8.8.8", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  auto transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  auto ssl_socket =
      dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, SingleFilterChainWithFilterStateMatch) {
  if (!use_matcher_) {
    return;
  }

  std::string yaml = R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - name: foo
    filter_chain_matcher:
      matcher_tree:
        input:
          name: filter_state
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.FilterStateInput
            key: filter_state_key
        exact_match_map:
          map:
            "filter_state_value":
              action:
                name: foo
                typed_config:
                  "@type": type.googleapis.com/google.protobuf.StringValue
                  value: foo
    )EOF";

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // No filter state value set - no match.
  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "", {}, "8.8.8.8", 111);
  EXPECT_EQ(filter_chain, nullptr);

  stream_info_.filterState()->setData("unknown_key",
                                      std::make_shared<Router::StringAccessorImpl>("unknown_value"),
                                      StreamInfo::FilterState::LifeSpan::Connection);

  // Filter state set to a non-matching key - no match.
  filter_chain = findFilterChain(1234, "127.0.0.1", "", "", {}, "8.8.8.8", 111);
  EXPECT_EQ(filter_chain, nullptr);

  stream_info_.filterState()->setData("filter_state_key",
                                      std::make_shared<Router::StringAccessorImpl>("unknown_value"),
                                      StreamInfo::FilterState::LifeSpan::Connection);

  // Filter state set to a matching key but unknown value - no match.
  filter_chain = findFilterChain(1234, "127.0.0.1", "", "", {}, "8.8.8.8", 111);
  EXPECT_EQ(filter_chain, nullptr);

  stream_info_.filterState()->setData(
      "filter_state_key", std::make_shared<Router::StringAccessorImpl>("filter_state_value"),
      StreamInfo::FilterState::LifeSpan::Connection);

  // Known filter state key and matching value - using 1st filter chain.
  filter_chain = findFilterChain(1234, "127.0.0.1", "", "", {}, "8.8.8.8", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_EQ(filter_chain->name(), "foo");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, SingleFilterChainWithApplicationProtocolMatch) {
  std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        application_protocols: "http/1.1"
        source_type: ANY
      name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
  )EOF",
                                                 Network::Address::IpVersion::v4);
  if (use_matcher_) {
    // TODO(kyessenov) Switch to using prefix/suffix/containment matching for ALPN.
    yaml = yaml + R"EOF(
    filter_chain_matcher:
      matcher_tree:
        input:
          name: application
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.ApplicationProtocolInput
        exact_match_map:
          map:
            "'h2','http/1.1'":
              action:
                name: foo
                typed_config:
                  "@type": type.googleapis.com/google.protobuf.StringValue
                  value: foo
    )EOF";
  }

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // TLS client without ALPN - no match.
  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "8.8.8.8", 111);
  EXPECT_EQ(filter_chain, nullptr);

  // TLS client with "http/1.1" ALPN - using 1st filter chain.
  filter_chain = findFilterChain(
      1234, "127.0.0.1", "", "tls",
      {Http::Utility::AlpnNames::get().Http2, Http::Utility::AlpnNames::get().Http11}, "8.8.8.8",
      111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  auto transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  auto ssl_socket =
      dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");
}

// Define a source_type filter chain match and test against it.
TEST_P(ListenerManagerImplWithRealFiltersTest, SingleFilterChainWithSourceTypeMatch) {
  std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        source_type: SAME_IP_OR_LOOPBACK
      name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
  )EOF",
                                                 Network::Address::IpVersion::v4);
  if (use_matcher_) {
    yaml = yaml + R"EOF(
    filter_chain_matcher:
      matcher_tree:
        input:
          name: source-type
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.SourceTypeInput
        exact_match_map:
          map:
            local:
              action:
                name: foo
                typed_config:
                  "@type": type.googleapis.com/google.protobuf.StringValue
                  value: foo
    )EOF";
  }

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // EXTERNAL IPv4 client without "http/1.1" ALPN - no match.
  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "8.8.8.8", 111);
  EXPECT_EQ(filter_chain, nullptr);

  // LOCAL IPv4 client with "http/1.1" ALPN - using 1st filter chain.
  filter_chain = findFilterChain(
      1234, "127.0.0.1", "", "tls",
      {Http::Utility::AlpnNames::get().Http2, Http::Utility::AlpnNames::get().Http11}, "127.0.0.1",
      111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  auto transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  auto ssl_socket =
      dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");

  // LOCAL UDS client with "http/1.1" ALPN - using 1st filter chain.
  filter_chain = findFilterChain(
      0, "/tmp/test.sock", "", "tls",
      {Http::Utility::AlpnNames::get().Http2, Http::Utility::AlpnNames::get().Http11},
      "/tmp/test.sock", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  ssl_socket = dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");
}

// Verify source IP matches.
TEST_P(ListenerManagerImplWithRealFiltersTest, SingleFilterChainWithSourceIpMatch) {
  std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        source_prefix_ranges:
          - address_prefix: 10.0.0.1
            prefix_len: 24
      name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
  )EOF",
                                                 Network::Address::IpVersion::v4);
  if (use_matcher_) {
    yaml = yaml + R"EOF(
    filter_chain_matcher:
      matcher_tree:
        input:
          name: ip
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.SourceIPInput
        custom_match:
          name: ip-matcher
          typed_config:
            "@type": type.googleapis.com/xds.type.matcher.v3.IPMatcher
            range_matchers:
            - ranges:
              - address_prefix: 10.0.0.1
                prefix_len: 24
              on_match:
                action:
                  name: foo
                  typed_config:
                    "@type": type.googleapis.com/google.protobuf.StringValue
                    value: foo
    )EOF";
  }

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // IPv4 client with source 10.0.1.1. No match.
  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "10.0.1.1", 111);
  EXPECT_EQ(filter_chain, nullptr);

  // IPv4 client with source 10.0.0.10, Match.
  filter_chain = findFilterChain(
      1234, "127.0.0.1", "", "tls",
      {Http::Utility::AlpnNames::get().Http2, Http::Utility::AlpnNames::get().Http11}, "10.0.0.10",
      111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  auto transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  auto ssl_socket =
      dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");

  // IPv6 client. No match.
  filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {},
                                 "2001:0db8:85a3:0000:0000:8a2e:0370:7334", 111);
  EXPECT_EQ(filter_chain, nullptr);

  // UDS client. No match.
  filter_chain = findFilterChain(
      0, "/tmp/test.sock", "", "tls",
      {Http::Utility::AlpnNames::get().Http2, Http::Utility::AlpnNames::get().Http11},
      "/tmp/test.sock", 0);
  ASSERT_EQ(filter_chain, nullptr);
}

// Verify source IPv6 matches.
TEST_P(ListenerManagerImplWithRealFiltersTest, SingleFilterChainWithSourceIpv6Match) {
  std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        source_prefix_ranges:
          - address_prefix: 2001:0db8:85a3:0000:0000:0000:0000:0000
            prefix_len: 64
      name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
  )EOF",
                                                 Network::Address::IpVersion::v4);
  if (use_matcher_) {
    yaml = yaml + R"EOF(
    filter_chain_matcher:
      matcher_tree:
        input:
          name: ip
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.SourceIPInput
        custom_match:
          name: ip-matcher
          typed_config:
            "@type": type.googleapis.com/xds.type.matcher.v3.IPMatcher
            range_matchers:
            - ranges:
              - address_prefix: 2001:0db8:85a3:0000:0000:0000:0000:0000
                prefix_len: 64
              on_match:
                action:
                  name: foo
                  typed_config:
                    "@type": type.googleapis.com/google.protobuf.StringValue
                    value: foo
    )EOF";
  }

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // IPv6 client with matching subnet. Match.
  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {},
                                      "2001:0db8:85a3:0000:0000:8a2e:0370:7334", 111);
  EXPECT_NE(filter_chain, nullptr);

  // IPv6 client with non-matching subnet. No match.
  filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {},
                                 "2001:0db8:85a3:0001:0000:8a2e:0370:7334", 111);
  EXPECT_EQ(filter_chain, nullptr);
}

// Verify source port matches.
TEST_P(ListenerManagerImplWithRealFiltersTest, SingleFilterChainWithSourcePortMatch) {
  std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        source_ports:
          - 100
      name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
  )EOF",
                                                 Network::Address::IpVersion::v4);
  if (use_matcher_) {
    yaml = yaml + R"EOF(
    filter_chain_matcher:
      matcher_tree:
        input:
          name: port
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.SourcePortInput
        exact_match_map:
          map:
            "100":
              action:
                name: foo
                typed_config:
                  "@type": type.googleapis.com/google.protobuf.StringValue
                  value: foo
    )EOF";
  }

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // Client with source port 100. Match.
  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "127.0.0.1", 100);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  auto transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  auto ssl_socket =
      dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");

  // Client with source port 101. No match.
  filter_chain = findFilterChain(
      1234, "8.8.8.8", "", "tls",
      {Http::Utility::AlpnNames::get().Http2, Http::Utility::AlpnNames::get().Http11}, "4.4.4.4",
      101);
  ASSERT_EQ(filter_chain, nullptr);
}

// Define multiple source_type filter chain matches and test against them.
TEST_P(ListenerManagerImplWithRealFiltersTest, MultipleFilterChainsWithSourceTypeMatch) {
  std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        source_type: SAME_IP_OR_LOOPBACK
      name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
    - filter_chain_match:
        application_protocols: "http/1.1"
        source_type: EXTERNAL
      name: bar
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem" }
    - filter_chain_match:
        source_type: ANY
      name: baz
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_key.pem" }
  )EOF",
                                                 Network::Address::IpVersion::v4);
  if (use_matcher_) {
    // TODO(kyessenov) Switch to using prefix/suffix/containment matching for ALPN.
    yaml = yaml + R"EOF(
    filter_chain_matcher:
      matcher_tree:
        input:
          name: source-type
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.SourceTypeInput
        exact_match_map:
          map:
            local:
              matcher:
                matcher_tree:
                  input:
                    name: application
                    typed_config:
                      "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.ApplicationProtocolInput
                  exact_match_map:
                    map:
                      "'h2','http/1.1'":
                        action:
                          name: none
                          typed_config:
                            "@type": type.googleapis.com/google.protobuf.StringValue
                            value: none
                on_no_match:
                  action:
                    name: foo
                    typed_config:
                      "@type": type.googleapis.com/google.protobuf.StringValue
                      value: foo
      on_no_match:
        matcher:
          matcher_tree:
            input:
              name: application
              typed_config:
                "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.ApplicationProtocolInput
            exact_match_map:
              map:
                "'h2','http/1.1'":
                  action:
                    name: bar
                    typed_config:
                      "@type": type.googleapis.com/google.protobuf.StringValue
                      value: bar
          on_no_match:
            action:
              name: baz
              typed_config:
                "@type": type.googleapis.com/google.protobuf.StringValue
                value: baz
    )EOF";
  }

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // LOCAL TLS client with "http/1.1" ALPN - no match.
  auto filter_chain = findFilterChain(
      1234, "127.0.0.1", "", "tls",
      {Http::Utility::AlpnNames::get().Http2, Http::Utility::AlpnNames::get().Http11}, "127.0.0.1",
      111);
  EXPECT_EQ(filter_chain, nullptr);

  // LOCAL TLS client without "http/1.1" ALPN - using 1st filter chain.
  filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "127.0.0.1", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  auto transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  auto ssl_socket =
      dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");

  // EXTERNAL TLS client with "http/1.1" ALPN - using 2nd filter chain.
  filter_chain = findFilterChain(
      1234, "8.8.8.8", "", "tls",
      {Http::Utility::AlpnNames::get().Http2, Http::Utility::AlpnNames::get().Http11}, "4.4.4.4",
      111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  ssl_socket = dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto uri = ssl_socket->ssl()->uriSanLocalCertificate();
  EXPECT_EQ(uri[0], "spiffe://lyft.com/test-team");

  // EXTERNAL TLS client without "http/1.1" ALPN - using 3rd filter chain.
  filter_chain = findFilterChain(1234, "8.8.8.8", "", "tls", {}, "4.4.4.4", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  ssl_socket = dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 2);
  EXPECT_EQ(server_names.front(), "*.example.com");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, MultipleFilterChainsWithDestinationPortMatch) {
  std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        # empty
      name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem" }
    - filter_chain_match:
        destination_port: 8080
      name: bar
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
    - filter_chain_match:
        destination_port: 8081
      name: baz
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_key.pem" }
  )EOF",
                                                 Network::Address::IpVersion::v4);
  if (use_matcher_) {
    yaml = yaml + R"EOF(
    filter_chain_matcher:
      matcher_tree:
        input:
          name: port
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DestinationPortInput
        exact_match_map:
          map:
            "8080":
              action:
                name: bar
                typed_config:
                  "@type": type.googleapis.com/google.protobuf.StringValue
                  value: bar
            "8081":
              action:
                name: baz
                typed_config:
                  "@type": type.googleapis.com/google.protobuf.StringValue
                  value: baz
      on_no_match:
        action:
          name: foo
          typed_config:
            "@type": type.googleapis.com/google.protobuf.StringValue
            value: foo
    )EOF";
  }

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // IPv4 client connects to default port - using 1st filter chain.
  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "127.0.0.1", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  auto transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  auto ssl_socket =
      dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto uri = ssl_socket->ssl()->uriSanLocalCertificate();
  EXPECT_EQ(uri[0], "spiffe://lyft.com/test-team");

  // IPv4 client connects to port 8080 - using 2nd filter chain.
  filter_chain = findFilterChain(8080, "127.0.0.1", "", "tls", {}, "127.0.0.1", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  ssl_socket = dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");

  // IPv4 client connects to port 8081 - using 3rd filter chain.
  filter_chain = findFilterChain(8081, "127.0.0.1", "", "tls", {}, "127.0.0.1", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  ssl_socket = dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 2);
  EXPECT_EQ(server_names.front(), "*.example.com");

  // UDS client - using 1st filter chain.
  filter_chain = findFilterChain(0, "/tmp/test.sock", "", "tls", {}, "127.0.0.1", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  ssl_socket = dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  uri = ssl_socket->ssl()->uriSanLocalCertificate();
  EXPECT_EQ(uri[0], "spiffe://lyft.com/test-team");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, MultipleFilterChainsWithDestinationIPMatch) {
  std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        # empty
      name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem" }
    - filter_chain_match:
        prefix_ranges: { address_prefix: 192.168.0.1, prefix_len: 32 }
      name: bar
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
    - filter_chain_match:
        prefix_ranges: { address_prefix: 192.168.0.0, prefix_len: 16 }
      name: baz
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_key.pem" }
  )EOF",
                                                 Network::Address::IpVersion::v4);
  if (use_matcher_) {
    yaml = yaml + R"EOF(
    filter_chain_matcher:
      matcher_tree:
        input:
          name: ip
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DestinationIPInput
        custom_match:
          name: ip-matcher
          typed_config:
            "@type": type.googleapis.com/xds.type.matcher.v3.IPMatcher
            range_matchers:
            - ranges:
              - address_prefix: 192.168.0.1
                prefix_len: 32
              on_match:
                action:
                  name: bar
                  typed_config:
                    "@type": type.googleapis.com/google.protobuf.StringValue
                    value: bar
            - ranges:
              - address_prefix: 192.168.0.0
                prefix_len: 16
              on_match:
                action:
                  name: baz
                  typed_config:
                    "@type": type.googleapis.com/google.protobuf.StringValue
                    value: baz
      on_no_match:
        action:
          name: foo
          typed_config:
            "@type": type.googleapis.com/google.protobuf.StringValue
            value: foo
    )EOF";
  }

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // UDS client connects - using 1st filter chain with no IP match
  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "127.0.0.1", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  auto transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  auto ssl_socket =
      dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto uri = ssl_socket->ssl()->uriSanLocalCertificate();
  EXPECT_EQ(uri[0], "spiffe://lyft.com/test-team");

  // IPv4 client connects to default IP - using 1st filter chain.
  filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "127.0.0.1", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  ssl_socket = dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  uri = ssl_socket->ssl()->uriSanLocalCertificate();
  EXPECT_EQ(uri[0], "spiffe://lyft.com/test-team");

  // IPv4 client connects to exact IP match - using 2nd filter chain.
  filter_chain = findFilterChain(1234, "192.168.0.1", "", "tls", {}, "127.0.0.1", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  ssl_socket = dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");

  // IPv4 client connects to wildcard IP match - using 3rd filter chain.
  filter_chain = findFilterChain(1234, "192.168.1.1", "", "tls", {}, "192.168.1.1", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  ssl_socket = dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 2);
  EXPECT_EQ(server_names.front(), "*.example.com");

  // UDS client - using 1st filter chain.
  filter_chain = findFilterChain(0, "/tmp/test.sock", "", "tls", {}, "/tmp/test.sock", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  ssl_socket = dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  uri = ssl_socket->ssl()->uriSanLocalCertificate();
  EXPECT_EQ(uri[0], "spiffe://lyft.com/test-team");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, MultipleFilterChainsWithDirectSourceIPMatch) {
  std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        # empty
      name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem" }
    - filter_chain_match:
        direct_source_prefix_ranges: { address_prefix: 192.168.0.1, prefix_len: 32 }
      name: bar
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
    - filter_chain_match:
        direct_source_prefix_ranges: { address_prefix: 192.168.0.0, prefix_len: 16 }
      name: baz
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_key.pem" }
  )EOF",
                                                 Network::Address::IpVersion::v4);
  if (use_matcher_) {
    yaml = yaml + R"EOF(
    filter_chain_matcher:
      matcher_tree:
        input:
          name: ip
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DirectSourceIPInput
        custom_match:
          name: ip-matcher
          typed_config:
            "@type": type.googleapis.com/xds.type.matcher.v3.IPMatcher
            range_matchers:
            - ranges:
              - address_prefix: 192.168.0.1
                prefix_len: 32
              on_match:
                action:
                  name: bar
                  typed_config:
                    "@type": type.googleapis.com/google.protobuf.StringValue
                    value: bar
            - ranges:
              - address_prefix: 192.168.0.0
                prefix_len: 16
              on_match:
                action:
                  name: baz
                  typed_config:
                    "@type": type.googleapis.com/google.protobuf.StringValue
                    value: baz
      on_no_match:
        action:
          name: foo
          typed_config:
            "@type": type.googleapis.com/google.protobuf.StringValue
            value: foo
    )EOF";
  }

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // UDS client connects - using 1st filter chain with no IP match
  auto filter_chain = findFilterChain(1234, "/uds_1", "", "tls", {}, "/uds_2", 111, "/uds_3");
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  auto transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  auto ssl_socket =
      dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto uri = ssl_socket->ssl()->uriSanLocalCertificate();
  EXPECT_EQ(uri[0], "spiffe://lyft.com/test-team");

  // IPv4 client connects to default IP - using 1st filter chain.
  filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "127.0.0.1", 111, "127.0.0.1");
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  ssl_socket = dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  uri = ssl_socket->ssl()->uriSanLocalCertificate();
  EXPECT_EQ(uri[0], "spiffe://lyft.com/test-team");

  // IPv4 client connects to exact IP match - using 2nd filter chain.
  filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "127.0.0.1", 111, "192.168.0.1");
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  ssl_socket = dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");

  // IPv4 client connects to wildcard IP match - using 3rd filter chain.
  filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "127.0.0.1", 111, "192.168.1.1");
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  ssl_socket = dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 2);
  EXPECT_EQ(server_names.front(), "*.example.com");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, MultipleFilterChainsWithServerNamesMatch) {
  if (use_matcher_) {
    GTEST_SKIP() << "Server name matching not implemented for unified matcher";
  }
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        # empty
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem" }
          session_ticket_keys:
            keys:
            - filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
    - filter_chain_match:
        server_names: "server1.example.com"
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
          session_ticket_keys:
            keys:
            - filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
    - filter_chain_match:
        server_names: "*.com"
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_key.pem" }
          session_ticket_keys:
            keys:
            - filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // TLS client without SNI - using 1st filter chain.
  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "127.0.0.1", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  auto transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  auto ssl_socket =
      dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto uri = ssl_socket->ssl()->uriSanLocalCertificate();
  EXPECT_EQ(uri[0], "spiffe://lyft.com/test-team");

  // TLS client with exact SNI match - using 2nd filter chain.
  filter_chain =
      findFilterChain(1234, "127.0.0.1", "server1.example.com", "tls", {}, "127.0.0.1", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  ssl_socket = dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");

  // TLS client with wildcard SNI match - using 3rd filter chain.
  filter_chain =
      findFilterChain(1234, "127.0.0.1", "server2.example.com", "tls", {}, "127.0.0.1", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  ssl_socket = dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 2);
  EXPECT_EQ(server_names.front(), "*.example.com");

  // TLS client with wildcard SNI match - using 3rd filter chain.
  filter_chain =
      findFilterChain(1234, "127.0.0.1", "www.wildcard.com", "tls", {}, "127.0.0.1", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  ssl_socket = dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 2);
  EXPECT_EQ(server_names.front(), "*.example.com");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, MultipleFilterChainsWithTransportProtocolMatch) {
  std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        # empty
      name: foo
    - filter_chain_match:
        transport_protocol: "tls"
      name: bar
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
  )EOF",
                                                 Network::Address::IpVersion::v4);
  if (use_matcher_) {
    yaml = yaml + R"EOF(
    filter_chain_matcher:
      matcher_tree:
        input:
          name: transport
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.TransportProtocolInput
        exact_match_map:
          map:
            "tls":
              action:
                name: bar
                typed_config:
                  "@type": type.googleapis.com/google.protobuf.StringValue
                  value: bar
      on_no_match:
        action:
          name: foo
          typed_config:
            "@type": type.googleapis.com/google.protobuf.StringValue
            value: foo
    )EOF";
  }

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // TCP client - using 1st filter chain.
  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "raw_buffer", {}, "127.0.0.1", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_FALSE(filter_chain->transportSocketFactory().implementsSecureTransport());

  // TLS client - using 2nd filter chain.
  filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "127.0.0.1", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  auto transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  auto ssl_socket =
      dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, MultipleFilterChainsWithFilterStateMatch) {
  if (!use_matcher_) {
    return;
  }

  std::string yaml = R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - name: foo
    - name: bar
    filter_chain_matcher:
      matcher_tree:
        input:
          name: filter_state
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.FilterStateInput
            key: filter_state_key
        exact_match_map:
          map:
            "filter_state_value":
              action:
                name: bar
                typed_config:
                  "@type": type.googleapis.com/google.protobuf.StringValue
                  value: bar
      on_no_match:
        action:
          name: foo
          typed_config:
            "@type": type.googleapis.com/google.protobuf.StringValue
            value: foo
    )EOF";

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // No filter state value set - match foo.
  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "", {}, "8.8.8.8", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_EQ(filter_chain->name(), "foo");

  stream_info_.filterState()->setData("unknown_key",
                                      std::make_shared<Router::StringAccessorImpl>("unknown_value"),
                                      StreamInfo::FilterState::LifeSpan::Connection);

  // Filter state set to a non-matching key - no match.
  filter_chain = findFilterChain(1234, "127.0.0.1", "", "", {}, "8.8.8.8", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_EQ(filter_chain->name(), "foo");

  stream_info_.filterState()->setData("filter_state_key",
                                      std::make_shared<Router::StringAccessorImpl>("unknown_value"),
                                      StreamInfo::FilterState::LifeSpan::Connection);

  // Filter state set to a matching key but unknown value - no match.
  filter_chain = findFilterChain(1234, "127.0.0.1", "", "", {}, "8.8.8.8", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_EQ(filter_chain->name(), "foo");

  stream_info_.filterState()->setData(
      "filter_state_key", std::make_shared<Router::StringAccessorImpl>("filter_state_value"),
      StreamInfo::FilterState::LifeSpan::Connection);

  // Known filter state key and matching value - using 1st filter chain.
  filter_chain = findFilterChain(1234, "127.0.0.1", "", "", {}, "8.8.8.8", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_EQ(filter_chain->name(), "bar");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, MultipleFilterChainsWithApplicationProtocolMatch) {
  std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - name: foo
      filter_chain_match:
        # empty
    - name: bar
      filter_chain_match:
        application_protocols: ["dummy", "h2"]
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
  )EOF",
                                                 Network::Address::IpVersion::v4);
  if (use_matcher_) {
    yaml = yaml + R"EOF(
    filter_chain_matcher:
      matcher_tree:
        input:
          name: transport
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.ApplicationProtocolInput
        exact_match_map:
          map:
            "'h2','http/1.1'":
              action:
                name: bar
                typed_config:
                  "@type": type.googleapis.com/google.protobuf.StringValue
                  value: bar
      on_no_match:
        action:
          name: foo
          typed_config:
            "@type": type.googleapis.com/google.protobuf.StringValue
            value: foo
    )EOF";
  }

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // TLS client without ALPN - using 1st filter chain.
  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "127.0.0.1", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_FALSE(filter_chain->transportSocketFactory().implementsSecureTransport());

  // TLS client with "h2,http/1.1" ALPN - using 2nd filter chain.
  filter_chain = findFilterChain(
      1234, "127.0.0.1", "", "tls",
      {Http::Utility::AlpnNames::get().Http2, Http::Utility::AlpnNames::get().Http11}, "127.0.0.1",
      111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  auto transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  auto ssl_socket =
      dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, MultipleFilterChainsWithMultipleRequirementsMatch) {
  if (use_matcher_) {
    GTEST_SKIP() << "ALPN list and server name matching not implemented for unified matcher";
  }
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        # empty
    - filter_chain_match:
        server_names: ["www.example.com", "server1.example.com"]
        transport_protocol: "tls"
        application_protocols: ["dummy", "h2"]
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // TLS client without SNI and ALPN - using 1st filter chain.
  auto filter_chain = findFilterChain(1234, "127.0.0.1", "", "tls", {}, "127.0.0.1", 111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_FALSE(filter_chain->transportSocketFactory().implementsSecureTransport());

  // TLS client with exact SNI match but without ALPN - no match (SNI blackholed by
  // configuration).
  filter_chain =
      findFilterChain(1234, "127.0.0.1", "server1.example.com", "tls", {}, "127.0.0.1", 111);
  EXPECT_EQ(filter_chain, nullptr);

  // TLS client with ALPN match but without SNI - using 1st filter chain.
  filter_chain = findFilterChain(
      1234, "127.0.0.1", "", "tls",
      {Http::Utility::AlpnNames::get().Http2, Http::Utility::AlpnNames::get().Http11}, "127.0.0.1",
      111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_FALSE(filter_chain->transportSocketFactory().implementsSecureTransport());

  // TLS client with exact SNI match and ALPN match - using 2nd filter chain.
  filter_chain = findFilterChain(
      1234, "127.0.0.1", "server1.example.com", "tls",
      {Http::Utility::AlpnNames::get().Http2, Http::Utility::AlpnNames::get().Http11}, "127.0.0.1",
      111);
  ASSERT_NE(filter_chain, nullptr);
  EXPECT_TRUE(filter_chain->transportSocketFactory().implementsSecureTransport());
  auto transport_socket = filter_chain->transportSocketFactory().createDownstreamTransportSocket();
  auto ssl_socket =
      dynamic_cast<Extensions::TransportSockets::Tls::SslSocket*>(transport_socket.get());
  auto server_names = ssl_socket->ssl()->dnsSansLocalCertificate();
  EXPECT_EQ(server_names.size(), 1);
  EXPECT_EQ(server_names.front(), "server1.example.com");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, MultipleFilterChainsWithDifferentSessionTicketKeys) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        server_names: "example.com"
      name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
          session_ticket_keys:
            keys:
            - filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
    - filter_chain_match:
        server_names: "www.example.com"
      name: bar
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
          session_ticket_keys:
            keys:
            - filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_b"
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());
}

TEST_P(ListenerManagerImplWithRealFiltersTest,
       MultipleFilterChainsWithMixedUseOfSessionTicketKeys) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        server_names: "example.com"
      name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
          session_ticket_keys:
            keys:
            - filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
    - filter_chain_match:
        server_names: "www.example.com"
      name: bar
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, SingleFilterChainWithInvalidDestinationIPMatch) {
  std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        prefix_ranges: { address_prefix: a.b.c.d, prefix_len: 32 }
      name: foo
  )EOF",
                                                 Network::Address::IpVersion::v4);

  if (use_matcher_) {
    yaml = yaml + R"EOF(
    filter_chain_matcher:
      matcher_tree:
        input:
          name: ip
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DestinationIPInput
        custom_match:
          name: ip-matcher
          typed_config:
            "@type": type.googleapis.com/xds.type.matcher.v3.IPMatcher
            range_matchers:
            - ranges:
              - address_prefix: a.b.c.d
                prefix_len: 32
              on_match:
                action:
                  name: foo
                  typed_config:
                    "@type": type.googleapis.com/google.protobuf.StringValue
                    value: foo
    )EOF";
  }

  if (use_matcher_) {
    EXPECT_THROW_WITH_MESSAGE(
        addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
        "cannot create a filter chain matcher: malformed IP address: a.b.c.d");
  } else {
    EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                              "malformed IP address: a.b.c.d");
  }
}

TEST_P(ListenerManagerImplWithRealFiltersTest, SingleFilterChainWithInvalidServerNamesMatch) {
  if (use_matcher_) {
    GTEST_SKIP() << "Server name matching not implemented for unified matcher";
  }
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - filter_chain_match:
        server_names: "*w.example.com"
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                            "error adding listener '127.0.0.1:1234': partial wildcards are not "
                            "supported in \"server_names\"");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, MultipleFilterChainsWithSameMatch) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - name : foo
      filter_chain_match:
        transport_protocol: "tls"
    - name: bar
      filter_chain_match:
        transport_protocol: "tls"
  )EOF",
                                                       Network::Address::IpVersion::v4);

  if (use_matcher_) {
    EXPECT_NO_THROW(addOrUpdateListener(parseListenerFromV3Yaml(yaml)));
    return;
  }
  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                            "error adding listener '127.0.0.1:1234': filter chain 'bar' has "
                            "the same matching rules defined as 'foo'"
#ifdef ENVOY_ENABLE_YAML
                            ". duplicate matcher is: {\"transport_protocol\":\"tls\"}"
#endif
  );
}

TEST_P(ListenerManagerImplWithRealFiltersTest,
       MultipleFilterChainsWithSameMatchPlusUnimplementedFields) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - name: foo
      filter_chain_match:
        transport_protocol: "tls"
    - name: bar
      filter_chain_match:
        transport_protocol: "tls"
        address_suffix: 127.0.0.0
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_THROW_WITH_MESSAGE(
      addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
      "error adding listener '127.0.0.1:1234': filter chain 'bar' contains unimplemented fields");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, MultipleFilterChainsWithOverlappingRules) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: "envoy.filters.listener.test"
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestInspectorFilterConfig
    filter_chains:
    - name: foo
      filter_chain_match:
        server_names: "example.com"
    - name: bar
      filter_chain_match:
        server_names: ["example.com", "www.example.com"]
  )EOF",
                                                       Network::Address::IpVersion::v4);

  if (use_matcher_) {
    EXPECT_NO_THROW(addOrUpdateListener(parseListenerFromV3Yaml(yaml)));
    return;
  }
  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                            "error adding listener '127.0.0.1:1234': multiple filter chains with "
                            "overlapping matching rules are defined");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, MatcherFilterChainWithoutName) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: tls_inspector
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.filters.listener.tls_inspector.v3.TlsInspector
    filter_chain_matcher:
      matcher_tree:
        input:
          name: port
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DestinationPortInput
        exact_match_map:
          map:
            "10000":
              action:
                name: foo
                typed_config:
                  "@type": type.googleapis.com/google.protobuf.StringValue
                  value: foo
    filter_chains:
    - filters: []
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                            "error adding listener '127.0.0.1:1234': \"name\" field is required "
                            "when using a listener matcher");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, MatcherFilterChainWithDuplicateName) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    listener_filters:
    - name: tls_inspector
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.filters.listener.tls_inspector.v3.TlsInspector
    filter_chain_matcher:
      matcher_tree:
        input:
          name: port
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DestinationPortInput
        exact_match_map:
          map:
            "10000":
              action:
                name: foo
                typed_config:
                  "@type": type.googleapis.com/google.protobuf.StringValue
                  value: foo
    filter_chains:
    - name: foo
      filters: []
    - name: foo
      filters: []
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                            "error adding listener '127.0.0.1:1234': \"name\" field is duplicated "
                            "with value 'foo'");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, TlsCertificateInline) {
  const std::string cert = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns3_chain.pem"));
  const std::string pkey = TestEnvironment::readFileToStringForTest(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns3_key.pem"));
  const std::string ca = TestEnvironment::readFileToStringForTest(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));
  const std::string yaml = absl::StrCat(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    filter_chains:
    - name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { inline_string: ")EOF",
                                        absl::CEscape(cert), R"EOF(" }
                private_key: { inline_string: ")EOF",
                                        absl::CEscape(pkey), R"EOF(" }
            validation_context:
              trusted_ca: { inline_string: ")EOF",
                                        absl::CEscape(ca), R"EOF(" }
  )EOF");

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, TlsCertificateChainInlinePrivateKeyFilename) {
  const std::string cert = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns3_chain.pem"));
  const std::string yaml = TestEnvironment::substitute(absl::StrCat(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    filter_chains:
    - name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_key.pem" }
                certificate_chain: { inline_string: ")EOF",
                                                                    absl::CEscape(cert), R"EOF(" }
  )EOF"),
                                                       Network::Address::IpVersion::v4);

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, TlsCertificateIncomplete) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    filter_chains:
    - name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_chain.pem" }
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                            "Failed to load incomplete private key from path: ");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, TlsCertificateInvalidCertificateChain) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    filter_chains:
    - name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { inline_string: "invalid" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_key.pem" }
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                            "Failed to load certificate chain from <inline>");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, TlsCertificateInvalidIntermediateCA) {
  const std::string leaf = TestEnvironment::readFileToStringForTest(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns3_cert.pem"));
  const std::string yaml = TestEnvironment::substitute(
      absl::StrCat(
          R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    filter_chains:
    - name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { inline_string: ")EOF",
          absl::CEscape(leaf),
          R"EOF(\n-----BEGIN CERTIFICATE-----\nDEFINITELY_INVALID_CERTIFICATE\n-----END CERTIFICATE-----" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_key.pem" }
  )EOF"),
      Network::Address::IpVersion::v4);

  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                            "Failed to load certificate chain from <inline>");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, TlsCertificateInvalidPrivateKey) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    filter_chains:
    - name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_chain.pem" }
                private_key: { inline_string: "invalid" }
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                            "Failed to load private key from <inline>, "
                            "Cause: error:0900006e:PEM routines:OPENSSL_internal:NO_START_LINE");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, TlsCertificateInvalidTrustedCA) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    filter_chains:
    - name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_chain.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_key.pem" }
            validation_context:
              trusted_ca: { inline_string: "invalid" }
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                            "Failed to load trusted CA certificates from <inline>");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, TlsCertificateCertPrivateKeyMismatch) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    filter_chains:
    - name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_chain.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns2_key.pem" }
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_THROW_WITH_REGEX(
      addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
      "Failed to load private key from .*, "
      "Cause: error:0b000074:X.509 certificate routines:OPENSSL_internal:KEY_VALUES_MISMATCH");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, Metadata) {
#ifdef SOL_IP
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    metadata: { filter_metadata: { com.bar.foo: { baz: test_value } } }
    traffic_direction: INBOUND
    filter_chains:
    - filter_chain_match:
      name: foo
      filters:
      - name: http
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager
          stat_prefix: metadata_test
          route_config:
            virtual_hosts:
            - name: "some_virtual_host"
              domains: ["some.domain"]
              routes:
              - match: { prefix: "/" }
                route: { cluster: service_foo }
    listener_filters:
    - name: "envoy.filters.listener.original_dst"
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.filters.listener.original_dst.v3.OriginalDst
  )EOF",
                                                       Network::Address::IpVersion::v4);
  Configuration::ListenerFactoryContext* listener_factory_context = nullptr;
  // Extract listener_factory_context avoid accessing private member.
  ON_CALL(listener_factory_, createListenerFilterFactoryList(_, _))
      .WillByDefault(
          [&listener_factory_context,
           this](const Protobuf::RepeatedPtrField<envoy::config::listener::v3::ListenerFilter>&
                     filters,
                 Configuration::ListenerFactoryContext& context)
              -> Filter::ListenerFilterFactoriesList {
            listener_factory_context = &context;
            return *ProdListenerComponentFactory::createListenerFilterFactoryListImpl(
                filters, context, *listener_factory_.getTcpListenerConfigProviderManager());
          });
  server_.server_factory_context_->cluster_manager_.initializeClusters({"service_foo"}, {});
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  ASSERT_NE(nullptr, listener_factory_context);
  EXPECT_EQ("test_value",
            Config::Metadata::metadataValue(&listener_factory_context->listenerInfo().metadata(),
                                            "com.bar.foo", "baz")
                .string_value());
  EXPECT_EQ(envoy::config::core::v3::INBOUND, listener_factory_context->listenerInfo().direction());
#endif
}

TEST_P(ListenerManagerImplWithRealFiltersTest, OriginalDstFilterWin32NoTrafficDirection) {
#ifdef WIN32
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1111 }
    filter_chains: {}
    listener_filters:
    - name: "envoy.filters.listener.original_dst"
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.filters.listener.original_dst.v3.OriginalDst
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml));
                            , EnvoyException,
                            "[Windows] Setting original destination filter on a listener without "
                            "specifying the traffic_direction."
                            "Configure the traffic_direction listener option");
#endif
}

TEST_P(ListenerManagerImplWithRealFiltersTest, OriginalDstFilterWin32NoFeatureSupport) {
#if defined(WIN32) && !defined(SOL_IP)
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1111 }
    filter_chains: {}
    traffic_direction: INBOUND
    listener_filters:
    - name: "envoy.filters.listener.original_dst"
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.filters.listener.original_dst.v3.OriginalDst
  )EOF",
                                                       Network::Address::IpVersion::v4);
  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml));
                            , EnvoyException,
                            "[Windows] Envoy was compiled without support for `SO_ORIGINAL_DST`, "
                            "the original destination filter cannot be used");
#endif
}

TEST_P(ListenerManagerImplWithRealFiltersTest, OriginalDstFilter) {
#ifdef SOL_IP
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1111 }
    filter_chains:
    - filters: []
      name: foo
    traffic_direction: INBOUND
    listener_filters:
    - name: "envoy.filters.listener.original_dst"
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.filters.listener.original_dst.v3.OriginalDst
  )EOF",
                                                       Network::Address::IpVersion::v4);
  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));

  Configuration::ListenerFactoryContext* listener_factory_context = nullptr;
  // Extract listener_factory_context to unit test functions.
  ON_CALL(listener_factory_, createListenerFilterFactoryList(_, _))
      .WillByDefault(
          [&listener_factory_context,
           this](const Protobuf::RepeatedPtrField<envoy::config::listener::v3::ListenerFilter>&
                     filters,
                 Configuration::ListenerFactoryContext& context)
              -> Filter::ListenerFilterFactoriesList {
            listener_factory_context = &context;
            return *ProdListenerComponentFactory::createListenerFilterFactoryListImpl(
                filters, context, *listener_factory_.getTcpListenerConfigProviderManager());
          });

  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());
  Network::ListenerConfig& listener = manager_->listeners().back().get();

  // Unit test PerListenerFactoryContextImpl for coverage.
  ASSERT_TRUE(listener_factory_context != nullptr);
  EXPECT_EQ(&listener_factory_context->initManager(), &listener.initManager());

  Network::FilterChainFactory& filterChainFactory = listener.filterChainFactory();
  Network::MockListenerFilterManager manager;

  // Return error when trying to retrieve the original dst on the invalid handle
  EXPECT_CALL(os_sys_calls_, getsockopt_(_, _, _, _, _)).WillRepeatedly(Return(-1));

  NiceMock<Network::MockListenerFilterCallbacks> callbacks;
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::AcceptedSocketImpl socket(std::make_unique<Network::IoSocketHandleImpl>(),
                                     Network::Address::InstanceConstSharedPtr{
                                         new Network::Address::Ipv4Instance("127.0.0.1", 1234)},
                                     Network::Address::InstanceConstSharedPtr{
                                         new Network::Address::Ipv4Instance("127.0.0.1", 5678)},
                                     overload_state, false);

  EXPECT_CALL(callbacks, socket()).WillOnce([&]() -> Network::ConnectionSocket& { return socket; });

  EXPECT_CALL(manager, addAcceptFilter_(_, _))
      .WillOnce([&](const Network::ListenerFilterMatcherSharedPtr&,
                    Network::ListenerFilterPtr& filter) -> void {
        EXPECT_EQ(Network::FilterStatus::Continue, filter->onAccept(callbacks));
      });

  EXPECT_TRUE(filterChainFactory.createListenerFilterChain(manager));
#endif
}

class OriginalDstTestFilter : public Extensions::ListenerFilters::OriginalDst::OriginalDstFilter {
public:
  OriginalDstTestFilter(
      const Extensions::ListenerFilters::OriginalDst::FilterConfigSharedPtr& config,
      const envoy::config::core::v3::TrafficDirection& traffic_direction)
      : Extensions::ListenerFilters::OriginalDst::OriginalDstFilter(config, traffic_direction) {}

private:
  Network::Utility::OriginalDstLookup lookupOriginalDst(Network::Socket&) override {
    return {std::make_shared<Network::Address::Ipv4Instance>("127.0.0.2", 2345)};
  }
};

class OriginalDstTestConfigFactory : public Configuration::NamedListenerFilterConfigFactory {
public:
  // NamedListenerFilterConfigFactory
  Network::ListenerFilterFactoryCb
  createListenerFilterFactoryFromProto(const Protobuf::Message&,
                                       const Network::ListenerFilterMatcherSharedPtr&,
                                       Configuration::ListenerFactoryContext& context) override {
    return [config = std::make_shared<Extensions::ListenerFilters::OriginalDst::FilterConfig>(
                context.listenerScope()),
            traffic_direction = context.listenerInfo().direction()](
               Network::ListenerFilterManager& filter_manager) -> void {
      filter_manager.addAcceptFilter(
          nullptr, std::make_unique<OriginalDstTestFilter>(config, traffic_direction));
    };
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<
        test::extensions::listener_managers::listener_manager::OriginalDstTestFilter>();
  }

  std::string name() const override { return "test.listener.original_dst"; }
};

TEST_P(ListenerManagerImplWithRealFiltersTest, OriginalDstTestFilterOutbound) {
#ifdef SOL_IP
  OriginalDstTestConfigFactory factory;
  Registry::InjectFactory<Configuration::NamedListenerFilterConfigFactory> registration(factory);

  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1111 }
    filter_chains:
    - filters: []
      name: foo
    traffic_direction: OUTBOUND
    listener_filters:
    - name: "test.listener.original_dst"
      typed_config:
        "@type": type.googleapis.com/test.extensions.listener_managers.listener_manager.OriginalDstTestFilter
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  Network::ListenerConfig& listener = manager_->listeners().back().get();

  Network::FilterChainFactory& filterChainFactory = listener.filterChainFactory();
  Network::MockListenerFilterManager manager;

  NiceMock<Network::MockListenerFilterCallbacks> callbacks;
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::AcceptedSocketImpl socket(
      std::make_unique<Network::IoSocketHandleImpl>(),
      std::make_unique<Network::Address::Ipv4Instance>("127.0.0.1", 1234),
      std::make_unique<Network::Address::Ipv4Instance>("127.0.0.1", 5678), overload_state, false);

#ifdef WIN32
  EXPECT_CALL(os_sys_calls_, ioctl(_, _, _, _, _, _, _));
  auto filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::TopSpan);
  EXPECT_CALL(callbacks, filterState()).WillOnce([&]() -> StreamInfo::FilterState& {
    return *filter_state;
  });
#endif
  EXPECT_CALL(callbacks, socket()).WillOnce([&]() -> Network::ConnectionSocket& { return socket; });

  EXPECT_CALL(manager, addAcceptFilter_(_, _))
      .WillOnce([&](const Network::ListenerFilterMatcherSharedPtr&,
                    Network::ListenerFilterPtr& filter) -> void {
        EXPECT_EQ(Network::FilterStatus::Continue, filter->onAccept(callbacks));
      });

  EXPECT_TRUE(filterChainFactory.createListenerFilterChain(manager));
  EXPECT_TRUE(socket.connectionInfoProvider().localAddressRestored());
  EXPECT_EQ("127.0.0.2:2345", socket.connectionInfoProvider().localAddress()->asString());
#endif
}

TEST_P(ListenerManagerImplWithRealFiltersTest, OriginalDstFilterStopsIteration) {
#if defined(WIN32) && defined(SOL_IP)
  OriginalDstTestConfigFactory factory;
  Registry::InjectFactory<Configuration::NamedListenerFilterConfigFactory> registration(factory);

  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1111 }
    filter_chains:
    - filters: []
      name: foo
    traffic_direction: OUTBOUND
    listener_filters:
    - name: "test.listener.original_dst"
      typed_config:
        "@type": type.googleapis.com/test.extensions.listener_managers.listener_manager.OriginalDstTestFilter
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  Network::ListenerConfig& listener = manager_->listeners().back().get();

  Network::FilterChainFactory& filterChainFactory = listener.filterChainFactory();
  Network::MockListenerFilterManager manager;

  NiceMock<Network::MockListenerFilterCallbacks> callbacks;
  auto io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
  // auto io_handle_raw_ptr = io_handle.get();
#ifdef WIN32
  EXPECT_CALL(os_sys_calls_, ioctl(_, _, _, _, _, _, _))
      .WillRepeatedly(testing::Return(Api::SysCallIntResult{-1, SOCKET_ERROR_NOT_SUP}));
#endif
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::AcceptedSocketImpl socket(
      std::make_unique<Network::IoSocketHandleImpl>(),
      std::make_unique<Network::Address::Ipv4Instance>("127.0.0.1", 1234),
      std::make_unique<Network::Address::Ipv4Instance>("127.0.0.1", 5678), overload_state, false);

  EXPECT_CALL(callbacks, socket()).WillOnce([&]() -> Network::ConnectionSocket& { return socket; });

  EXPECT_CALL(manager, addAcceptFilter_(_, _))
      .WillOnce([&](const Network::ListenerFilterMatcherSharedPtr&,
                    Network::ListenerFilterPtr& filter) -> void {
        EXPECT_EQ(Network::FilterStatus::StopIteration, filter->onAccept(callbacks));
      });
  EXPECT_TRUE(filterChainFactory.createListenerFilterChain(manager));
#endif
}

TEST_P(ListenerManagerImplWithRealFiltersTest, OriginalDstTestFilterInbound) {
#ifdef SOL_IP
  OriginalDstTestConfigFactory factory;
  Registry::InjectFactory<Configuration::NamedListenerFilterConfigFactory> registration(factory);

  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1111 }
    filter_chains:
    - filters: []
      name: foo
    traffic_direction: INBOUND
    listener_filters:
    - name: "test.listener.original_dst"
      typed_config:
        "@type": type.googleapis.com/test.extensions.listener_managers.listener_manager.OriginalDstTestFilter
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  Network::ListenerConfig& listener = manager_->listeners().back().get();

  Network::FilterChainFactory& filterChainFactory = listener.filterChainFactory();
  Network::MockListenerFilterManager manager;

  NiceMock<Network::MockListenerFilterCallbacks> callbacks;
  auto io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::AcceptedSocketImpl socket(
      std::move(io_handle), std::make_unique<Network::Address::Ipv4Instance>("127.0.0.1", 1234),
      std::make_unique<Network::Address::Ipv4Instance>("127.0.0.1", 5678), overload_state, false);

  EXPECT_CALL(callbacks, socket()).WillOnce([&]() -> Network::ConnectionSocket& { return socket; });

  EXPECT_CALL(manager, addAcceptFilter_(_, _))
      .WillOnce([&](const Network::ListenerFilterMatcherSharedPtr&,
                    Network::ListenerFilterPtr& filter) -> void {
        EXPECT_EQ(Network::FilterStatus::Continue, filter->onAccept(callbacks));
      });

  EXPECT_TRUE(filterChainFactory.createListenerFilterChain(manager));
  EXPECT_TRUE(socket.connectionInfoProvider().localAddressRestored());
  EXPECT_EQ("127.0.0.2:2345", socket.connectionInfoProvider().localAddress()->asString());
#endif
}

class OriginalDstTestFilterIPv6
    : public Extensions::ListenerFilters::OriginalDst::OriginalDstFilter {
public:
  OriginalDstTestFilterIPv6(
      const Extensions::ListenerFilters::OriginalDst::FilterConfigSharedPtr& config,
      const envoy::config::core::v3::TrafficDirection& traffic_direction)
      : Extensions::ListenerFilters::OriginalDst::OriginalDstFilter(config, traffic_direction) {}

private:
  Network::Utility::OriginalDstLookup lookupOriginalDst(Network::Socket&) override {
    return {std::make_shared<Network::Address::Ipv6Instance>("1::2", 2345)};
  }
};

TEST_P(ListenerManagerImplWithRealFiltersTest, OriginalDstTestFilterIPv6) {
  class OriginalDstTestConfigFactory : public Configuration::NamedListenerFilterConfigFactory {
  public:
    // NamedListenerFilterConfigFactory
    Network::ListenerFilterFactoryCb
    createListenerFilterFactoryFromProto(const Protobuf::Message&,
                                         const Network::ListenerFilterMatcherSharedPtr&,
                                         Configuration::ListenerFactoryContext& context) override {
      return [config = std::make_shared<Extensions::ListenerFilters::OriginalDst::FilterConfig>(
                  context.listenerScope()),
              traffic_direction = context.listenerInfo().direction()](
                 Network::ListenerFilterManager& filter_manager) -> void {
        filter_manager.addAcceptFilter(
            nullptr, std::make_unique<OriginalDstTestFilterIPv6>(config, traffic_direction));
      };
    }

    ProtobufTypes::MessagePtr createEmptyConfigProto() override {
      return std::make_unique<
          test::extensions::listener_managers::listener_manager::OriginalDstTestIPv6Filter>();
    }

    std::string name() const override { return "test.listener.original_dstipv6"; }
  };

  OriginalDstTestConfigFactory factory;
  Registry::InjectFactory<Configuration::NamedListenerFilterConfigFactory> registration(factory);

  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: ::0001, port_value: 1111 }
    filter_chains:
    - filters: []
      name: foo
    listener_filters:
    - name: "test.listener.original_dstipv6"
      typed_config:
        "@type": type.googleapis.com/test.extensions.listener_managers.listener_manager.OriginalDstTestIPv6Filter
  )EOF",
                                                       Network::Address::IpVersion::v6);

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  Network::ListenerConfig& listener = manager_->listeners().back().get();

  Network::FilterChainFactory& filterChainFactory = listener.filterChainFactory();
  Network::MockListenerFilterManager manager;

  NiceMock<Network::MockListenerFilterCallbacks> callbacks;
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::AcceptedSocketImpl socket(
      std::make_unique<Network::IoSocketHandleImpl>(),
      std::make_unique<Network::Address::Ipv6Instance>("::0001", 1234),
      std::make_unique<Network::Address::Ipv6Instance>("::0001", 5678), overload_state, false);

  EXPECT_CALL(callbacks, socket()).WillOnce([&]() -> Network::ConnectionSocket& { return socket; });

  EXPECT_CALL(manager, addAcceptFilter_(_, _))
      .WillOnce([&](const Network::ListenerFilterMatcherSharedPtr&,
                    Network::ListenerFilterPtr& filter) -> void {
        EXPECT_EQ(Network::FilterStatus::Continue, filter->onAccept(callbacks));
      });

  EXPECT_TRUE(filterChainFactory.createListenerFilterChain(manager));
  EXPECT_TRUE(socket.connectionInfoProvider().localAddressRestored());
  EXPECT_EQ("[1::2]:2345", socket.connectionInfoProvider().localAddress()->asString());
}

// Validate that when neither transparent nor freebind is not set in the
// Listener, we see no socket option set.
TEST_P(ListenerManagerImplWithRealFiltersTest, TransparentFreebindListenerDisabled) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    name: "TestListener"
    address:
      socket_address: { address: 127.0.0.1, port_value: 1111 }
    transparent: false
    freebind: false
    enable_reuse_port: false
    filter_chains:
    - filters: []
      name: foo
  )EOF",
                                                       Network::Address::IpVersion::v4);
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::NoReusePort, _, 0))
      .WillOnce([&](Network::Address::InstanceConstSharedPtr, Network::Socket::Type,
                    const Network::Socket::OptionsSharedPtr& options,
                    ListenerComponentFactory::BindType, const Network::SocketCreationOptions&,
                    uint32_t) {
        EXPECT_EQ(options, nullptr);
        return listener_factory_.socket_;
      });
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());
}

// Validate that when transparent is set in the Listener, we see the socket option
// propagated to setsockopt(). This is as close to an end-to-end test as we have
// for this feature, due to the complexity of creating an integration test
// involving the network stack. We only test the IPv4 case here, as the logic
// around IPv4/IPv6 handling is tested generically in
// socket_option_impl_test.cc.
TEST_P(ListenerManagerImplWithRealFiltersTest, TransparentListenerEnabled) {
  auto listener = createIPv4Listener("TransparentListener");
  listener.mutable_transparent()->set_value(true);
  listener.mutable_enable_reuse_port()->set_value(false);
  testSocketOption(listener, envoy::config::core::v3::SocketOption::STATE_PREBIND,
                   ENVOY_SOCKET_IP_TRANSPARENT, /* expected_value */ 1,
                   /* expected_num_options */ 2);
}

// Validate that when freebind is set in the Listener, we see the socket option
// propagated to setsockopt(). This is as close to an end-to-end test as we have
// for this feature, due to the complexity of creating an integration test
// involving the network stack. We only test the IPv4 case here, as the logic
// around IPv4/IPv6 handling is tested generically in
// socket_option_impl_test.cc.
TEST_P(ListenerManagerImplWithRealFiltersTest, FreebindListenerEnabled) {
  auto listener = createIPv4Listener("FreebindListener");
  listener.mutable_freebind()->set_value(true);
  listener.mutable_enable_reuse_port()->set_value(false);

  testSocketOption(listener, envoy::config::core::v3::SocketOption::STATE_PREBIND,
                   ENVOY_SOCKET_IP_FREEBIND, /* expected_value */ 1);
}

// Validate that when tcp_fast_open_queue_length is set in the Listener, we see the socket option
// propagated to setsockopt(). This is as close to an end-to-end test as we have
// for this feature, due to the complexity of creating an integration test
// involving the network stack. We only test the IPv4 case here, as the logic
// around IPv4/IPv6 handling is tested generically in
// socket_option_impl_test.cc.
TEST_P(ListenerManagerImplWithRealFiltersTest, FastOpenListenerEnabled) {
  auto listener = createIPv4Listener("FastOpenListener");
  listener.mutable_tcp_fast_open_queue_length()->set_value(1);
  listener.mutable_enable_reuse_port()->set_value(false);

  testSocketOption(listener, envoy::config::core::v3::SocketOption::STATE_LISTENING,
                   ENVOY_SOCKET_TCP_FASTOPEN, /* expected_value */ 1);
}

// Validate that when reuse_port is set in the Listener, we see the socket option
// propagated to setsockopt().
TEST_P(ListenerManagerImplWithRealFiltersTest, ReusePortListenerEnabledForTcp) {
  auto listener = createIPv4Listener("ReusePortListener");
  // When reuse_port is true, port should be 0 for creating the shared socket,
  // otherwise socket creation will be done on worker thread.
  listener.mutable_address()->mutable_socket_address()->set_port_value(0);
  if (default_bind_type == ListenerComponentFactory::BindType::ReusePort) {
    testSocketOption(listener, envoy::config::core::v3::SocketOption::STATE_PREBIND,
                     ENVOY_SOCKET_SO_REUSEPORT, /* expected_value */ 1,
                     /* expected_num_options */ 1, default_bind_type);
  }
}

TEST_P(ListenerManagerImplWithRealFiltersTest, ReusePortListenerDisabled) {
  auto listener = createIPv4Listener("UdpListener");
  listener.mutable_address()->mutable_socket_address()->set_protocol(
      envoy::config::core::v3::SocketAddress::UDP);
  // For UDP, verify that we fail if reuse_port is false and concurrency is > 1.
  listener.mutable_enable_reuse_port()->set_value(false);
  server_.options_.concurrency_ = 2;

  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(listener), EnvoyException,
                            "Listening on UDP when concurrency is > 1 without the SO_REUSEPORT "
                            "socket option results in "
                            "unstable packet proxying. Configure the reuse_port listener option "
                            "or set concurrency = 1.");
  EXPECT_EQ(0, manager_->listeners().size());
}

// Envoy throws exceptions for UDP listener with dynamic filter config.
TEST_P(ListenerManagerImplWithRealFiltersTest, UdpListenerWithDynamicFilterConfig) {
  auto listener = createIPv4Listener("UdpListener");
  listener.mutable_address()->mutable_socket_address()->set_protocol(
      envoy::config::core::v3::SocketAddress::UDP);
  auto* listener_filter = listener.add_listener_filters();
  listener_filter->set_name("bar");
  // Adding basic dynamic listener filter config.
  auto* discovery = listener_filter->mutable_config_discovery();
  discovery->add_type_urls(
      "type.googleapis.com/test.integration.filters.TestUdpListenerFilterConfig");
  discovery->set_apply_default_config_without_warming(false);
  EXPECT_THROW_WITH_MESSAGE(
      addOrUpdateListener(listener), EnvoyException,
      "UDP listener filter: bar is configured with unsupported dynamic configuration");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, LiteralSockoptListenerEnabled) {
  const envoy::config::listener::v3::Listener listener = parseListenerFromV3Yaml(R"EOF(
    name: SockOptsListener
    address:
      socket_address: { address: 127.0.0.1, port_value: 1111 }
    enable_reuse_port: false
    filter_chains:
    - filters: []
      name: foo
    socket_options: [
      # The socket goes through socket() and bind() but never listen(), so if we
      # ever saw (7, 8, 9) being applied it would cause a EXPECT_CALL failure.
      { level: 1, name: 2, int_value: 3, state: STATE_PREBIND },
      { level: 4, name: 5, int_value: 6, state: STATE_BOUND },
      { level: 7, name: 8, int_value: 9, state: STATE_LISTENING },
    ]
  )EOF");

  expectCreateListenSocket(envoy::config::core::v3::SocketOption::STATE_PREBIND,
                           /* expected_num_options */ 3,
                           ListenerComponentFactory::BindType::NoReusePort);
  expectSetsockopt(
      /* expected_sockopt_level */ 1,
      /* expected_sockopt_name */ 2,
      /* expected_value */ 3);
  expectSetsockopt(
      /* expected_sockopt_level */ 4,
      /* expected_sockopt_name */ 5,
      /* expected_value */ 6);
  addOrUpdateListener(listener);
  EXPECT_EQ(1U, manager_->listeners().size());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, ListenerKeepaliveEnabled) {
  if (!ENVOY_SOCKET_SO_KEEPALIVE.hasValue()) {
    GTEST_SKIP() << "Keepalive is not supported on this platform.";
  }

  const envoy::config::listener::v3::Listener listener = parseListenerFromV3Yaml(R"EOF(
    name: SockoptsListener
    address:
      socket_address: { address: 127.0.0.1, port_value: 1111 }
    additional_addresses:
    - address:
        socket_address: { address: 127.0.0.1, port_value: 2222 }
    enable_reuse_port: false
    filter_chains:
    - filters: []
      name: foo
    tcp_keepalive: {}
  )EOF");

  // Second address.
  expectCreateListenSocket(envoy::config::core::v3::SocketOption::STATE_PREBIND,
                           /* expected_num_options */ 1,
                           ListenerComponentFactory::BindType::NoReusePort);

  // First address.
  expectCreateListenSocket(envoy::config::core::v3::SocketOption::STATE_PREBIND,
                           /* expected_num_options */ 1,
                           ListenerComponentFactory::BindType::NoReusePort);

  expectSetsockopt(/* expected_sockopt_level */ ENVOY_SOCKET_SO_KEEPALIVE.level(),
                   /* expected_sockopt_name */ ENVOY_SOCKET_SO_KEEPALIVE.option(),
                   /* expected_value */ 1,
                   /* expected_num_calls */ 2);
  addOrUpdateListener(listener);
  EXPECT_EQ(1U, manager_->listeners().size());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, ListenerKeepaliveEnabledWithOpts) {
  if (!ENVOY_SOCKET_SO_KEEPALIVE.hasValue()) {
    GTEST_SKIP() << "Keepalive is not supported on this platform.";
  }

  const envoy::config::listener::v3::Listener listener = parseListenerFromV3Yaml(R"EOF(
    name: SockoptsListener
    address:
      socket_address: { address: 127.0.0.1, port_value: 1111 }
    additional_addresses:
    - address:
        socket_address: { address: 127.0.0.1, port_value: 2222 }
    enable_reuse_port: false
    filter_chains:
    - filters: []
      name: foo
    tcp_keepalive:
      keepalive_probes: 3
      keepalive_time: 4
      keepalive_interval: 5
  )EOF");

  // Second address.
  expectCreateListenSocket(envoy::config::core::v3::SocketOption::STATE_PREBIND,
                           /* expected_num_options */ 4,
                           ListenerComponentFactory::BindType::NoReusePort);

  // First address.
  expectCreateListenSocket(envoy::config::core::v3::SocketOption::STATE_PREBIND,
                           /* expected_num_options */ 4,
                           ListenerComponentFactory::BindType::NoReusePort);

  expectSetsockopt(/* expected_sockopt_level */ ENVOY_SOCKET_SO_KEEPALIVE.level(),
                   /* expected_sockopt_name */ ENVOY_SOCKET_SO_KEEPALIVE.option(),
                   /* expected_value */ 1,
                   /* expected_num_calls */ 2);

  expectSetsockopt(/* expected_sockopt_level */ ENVOY_SOCKET_TCP_KEEPCNT.level(),
                   /* expected_sockopt_name */ ENVOY_SOCKET_TCP_KEEPCNT.option(),
                   /* expected_value */ 3,
                   /* expected_num_calls */ 2);
  expectSetsockopt(/* expected_sockopt_level */ ENVOY_SOCKET_TCP_KEEPIDLE.level(),
                   /* expected_sockopt_name */ ENVOY_SOCKET_TCP_KEEPIDLE.option(),
                   /* expected_value */ 4,
                   /* expected_num_calls */ 2);
  expectSetsockopt(/* expected_sockopt_level */ ENVOY_SOCKET_TCP_KEEPINTVL.level(),
                   /* expected_sockopt_name */ ENVOY_SOCKET_TCP_KEEPINTVL.option(),
                   /* expected_value */ 5,
                   /* expected_num_calls */ 2);
  addOrUpdateListener(listener);
  EXPECT_EQ(1U, manager_->listeners().size());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, ListenerKeepaliveOnAdditionalAddressEnabled) {
  if (!ENVOY_SOCKET_SO_KEEPALIVE.hasValue()) {
    GTEST_SKIP() << "Keepalive is not supported on this platform.";
  }

  const envoy::config::listener::v3::Listener listener = parseListenerFromV3Yaml(R"EOF(
    name: SockoptsListener
    address:
      socket_address: { address: 127.0.0.1, port_value: 1111 }
    additional_addresses:
    - address:
        socket_address: { address: 127.0.0.1, port_value: 2222 }
      tcp_keepalive:
        keepalive_probes: 3
        keepalive_time: 4
        keepalive_interval: 5
    enable_reuse_port: false
    filter_chains:
    - filters: []
      name: foo
    tcp_keepalive: {}
  )EOF");

  // Second address.
  expectCreateListenSocket(envoy::config::core::v3::SocketOption::STATE_PREBIND,
                           /* expected_num_options */ 4,
                           ListenerComponentFactory::BindType::NoReusePort);

  // First address.
  expectCreateListenSocket(envoy::config::core::v3::SocketOption::STATE_PREBIND,
                           /* expected_num_options */ 1,
                           ListenerComponentFactory::BindType::NoReusePort);

  // First & Second address option.
  expectSetsockopt(/* expected_sockopt_level */ ENVOY_SOCKET_SO_KEEPALIVE.level(),
                   /* expected_sockopt_name */ ENVOY_SOCKET_SO_KEEPALIVE.option(),
                   /* expected_value */ 1,
                   /* expected_num_calls */ 2);

  // Second address options.
  expectSetsockopt(/* expected_sockopt_level */ ENVOY_SOCKET_TCP_KEEPCNT.level(),
                   /* expected_sockopt_name */ ENVOY_SOCKET_TCP_KEEPCNT.option(),
                   /* expected_value */ 3);
  expectSetsockopt(/* expected_sockopt_level */ ENVOY_SOCKET_TCP_KEEPIDLE.level(),
                   /* expected_sockopt_name */ ENVOY_SOCKET_TCP_KEEPIDLE.option(),
                   /* expected_value */ 4);
  expectSetsockopt(/* expected_sockopt_level */ ENVOY_SOCKET_TCP_KEEPINTVL.level(),
                   /* expected_sockopt_name */ ENVOY_SOCKET_TCP_KEEPINTVL.option(),
                   /* expected_value */ 5);
  addOrUpdateListener(listener);
  EXPECT_EQ(1U, manager_->listeners().size());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, ListenerKeepaliveAdditionalAddressOverrideDisable) {
  if (!ENVOY_SOCKET_SO_KEEPALIVE.hasValue()) {
    GTEST_SKIP() << "Keepalive is not supported on this platform.";
  }

  const envoy::config::listener::v3::Listener listener = parseListenerFromV3Yaml(R"EOF(
    name: SockoptsListener
    address:
      socket_address: { address: 127.0.0.1, port_value: 1111 }
    additional_addresses:
    - address:
        socket_address: { address: 127.0.0.1, port_value: 2222 }
      tcp_keepalive:
        keepalive_probes: 0
    enable_reuse_port: false
    filter_chains:
    - filters: []
      name: foo
    tcp_keepalive: {}
  )EOF");

  // Second address.
  expectCreateListenSocket(envoy::config::core::v3::SocketOption::STATE_PREBIND,
                           /* expected_num_options */ 0,
                           ListenerComponentFactory::BindType::NoReusePort);

  // First address.
  expectCreateListenSocket(envoy::config::core::v3::SocketOption::STATE_PREBIND,
                           /* expected_num_options */ 1,
                           ListenerComponentFactory::BindType::NoReusePort);

  // First address options.
  expectSetsockopt(/* expected_sockopt_level */ ENVOY_SOCKET_SO_KEEPALIVE.level(),
                   /* expected_sockopt_name */ ENVOY_SOCKET_SO_KEEPALIVE.option(),
                   /* expected_value */ 1,
                   /* expected_num_calls */ 1);

  addOrUpdateListener(listener);
  EXPECT_EQ(1U, manager_->listeners().size());
}

TEST_P(ListenerManagerImplWithRealFiltersTest,
       LiteralSockoptListenerEnabledWithMultiAddressesNoOverrideOpts) {
  const envoy::config::listener::v3::Listener listener = parseListenerFromV3Yaml(R"EOF(
    name: SockOptsListener
    address:
      socket_address: { address: 127.0.0.1, port_value: 1111 }
    additional_addresses:
    - address:
        socket_address: { address: 127.0.0.1, port_value: 2222 }
    enable_reuse_port: false
    filter_chains:
    - filters: []
      name: foo
    socket_options: [
      # The socket goes through socket() and bind() but never listen(), so if we
      # ever saw (7, 8, 9) being applied it would cause a EXPECT_CALL failure.
      { level: 1, name: 2, int_value: 3, state: STATE_PREBIND },
      { level: 4, name: 5, int_value: 6, state: STATE_BOUND },
      { level: 7, name: 8, int_value: 9, state: STATE_LISTENING },
    ]
  )EOF");

  // Second address.
  expectCreateListenSocket(envoy::config::core::v3::SocketOption::STATE_PREBIND,
                           /* expected_num_options */ 3,
                           ListenerComponentFactory::BindType::NoReusePort);
  // First address.
  expectCreateListenSocket(envoy::config::core::v3::SocketOption::STATE_PREBIND,
                           /* expected_num_options */ 3,
                           ListenerComponentFactory::BindType::NoReusePort);

  expectSetsockopt(
      /* expected_sockopt_level */ 1,
      /* expected_sockopt_name */ 2,
      /* expected_value */ 3,
      /* expected_num_calls */ 2);
  expectSetsockopt(
      /* expected_sockopt_level */ 4,
      /* expected_sockopt_name */ 5,
      /* expected_value */ 6,
      /* expected_num_calls */ 2);

  addOrUpdateListener(listener);
  EXPECT_EQ(1U, manager_->listeners().size());
}

TEST_P(ListenerManagerImplWithRealFiltersTest,
       LiteralSockoptListenerEnabledWithMultiAddressesOverrideOpts) {
  const envoy::config::listener::v3::Listener listener = parseListenerFromV3Yaml(R"EOF(
    name: SockOptsListener
    address:
      socket_address: { address: 127.0.0.1, port_value: 1111 }
    additional_addresses:
    - address:
        socket_address: { address: 127.0.0.1, port_value: 2222 }
      socket_options:
        socket_options: [
          # The socket goes through socket() and bind() but never listen(), so if we
          # ever saw (7, 8, 9) being applied it would cause a EXPECT_CALL failure.
          { level: 11, name: 12, int_value: 13, state: STATE_PREBIND },
          { level: 14, name: 15, int_value: 16, state: STATE_BOUND },
          { level: 17, name: 18, int_value: 19, state: STATE_LISTENING },
        ]
    enable_reuse_port: false
    filter_chains:
    - filters: []
      name: foo
    socket_options: [
      # The socket goes through socket() and bind() but never listen(), so if we
      # ever saw (7, 8, 9) being applied it would cause a EXPECT_CALL failure.
      { level: 1, name: 2, int_value: 3, state: STATE_PREBIND },
      { level: 4, name: 5, int_value: 6, state: STATE_BOUND },
      { level: 7, name: 8, int_value: 9, state: STATE_LISTENING },
    ]
  )EOF");

  // Second address.
  expectCreateListenSocket(envoy::config::core::v3::SocketOption::STATE_PREBIND,
                           /* expected_num_options */ 3,
                           ListenerComponentFactory::BindType::NoReusePort);
  // First address.
  expectCreateListenSocket(envoy::config::core::v3::SocketOption::STATE_PREBIND,
                           /* expected_num_options */ 3,
                           ListenerComponentFactory::BindType::NoReusePort);

  // First address' prebind options.
  expectSetsockopt(
      /* expected_sockopt_level */ 1,
      /* expected_sockopt_name */ 2,
      /* expected_value */ 3);
  // Second address' prebind options.
  expectSetsockopt(
      /* expected_sockopt_level */ 11,
      /* expected_sockopt_name */ 12,
      /* expected_value */ 13);
  // First address' bind options.
  expectSetsockopt(
      /* expected_sockopt_level */ 4,
      /* expected_sockopt_name */ 5,
      /* expected_value */ 6);
  // Second address' bind options.
  expectSetsockopt(
      /* expected_sockopt_level */ 14,
      /* expected_sockopt_name */ 15,
      /* expected_value */ 16);
  addOrUpdateListener(listener);
  EXPECT_EQ(1U, manager_->listeners().size());
}

TEST_P(ListenerManagerImplWithRealFiltersTest,
       LiteralSockoptListenerEnabledWithMultiAddressesEmptyOverrideOpts) {
  const envoy::config::listener::v3::Listener listener = parseListenerFromV3Yaml(R"EOF(
    name: SockOptsListener
    address:
      socket_address: { address: 127.0.0.1, port_value: 1111 }
    additional_addresses:
    - address:
        socket_address: { address: 127.0.0.1, port_value: 2222 }
      socket_options:
        socket_options: [ ]
    enable_reuse_port: false
    filter_chains:
    - filters: []
      name: foo
    socket_options: [
      # The socket goes through socket() and bind() but never listen(), so if we
      # ever saw (7, 8, 9) being applied it would cause a EXPECT_CALL failure.
      { level: 1, name: 2, int_value: 3, state: STATE_PREBIND },
      { level: 4, name: 5, int_value: 6, state: STATE_BOUND },
      { level: 7, name: 8, int_value: 9, state: STATE_LISTENING },
    ]
  )EOF");

  // Second address.
  expectCreateListenSocket(envoy::config::core::v3::SocketOption::STATE_PREBIND,
                           /* expected_num_options */ 0,
                           ListenerComponentFactory::BindType::NoReusePort);
  // First address.
  expectCreateListenSocket(envoy::config::core::v3::SocketOption::STATE_PREBIND,
                           /* expected_num_options */ 3,
                           ListenerComponentFactory::BindType::NoReusePort);

  // First address' prebind options.
  expectSetsockopt(
      /* expected_sockopt_level */ 1,
      /* expected_sockopt_name */ 2,
      /* expected_value */ 3);
  // First address' bind options.
  expectSetsockopt(
      /* expected_sockopt_level */ 4,
      /* expected_sockopt_name */ 5,
      /* expected_value */ 6);

  addOrUpdateListener(listener);
  EXPECT_EQ(1U, manager_->listeners().size());
}

TEST_P(ListenerManagerImplWithRealFiltersTest,
       LiteralSockoptListenerEnabledWithSocketOptOnAdditionalAddressOnly) {
  const envoy::config::listener::v3::Listener listener = parseListenerFromV3Yaml(R"EOF(
    name: SockOptsListener
    address:
      socket_address: { address: 127.0.0.1, port_value: 1111 }
    additional_addresses:
    - address:
        socket_address: { address: 127.0.0.1, port_value: 2222 }
      socket_options:
        socket_options: [
          # The socket goes through socket() and bind() but never listen(), so if we
          # ever saw (7, 8, 9) being applied it would cause a EXPECT_CALL failure.
          { level: 11, name: 12, int_value: 13, state: STATE_PREBIND },
          { level: 14, name: 15, int_value: 16, state: STATE_BOUND },
          { level: 17, name: 18, int_value: 19, state: STATE_LISTENING },
        ]
    enable_reuse_port: false
    filter_chains:
    - filters: []
      name: foo
  )EOF");

  // Second address.
  expectCreateListenSocket(envoy::config::core::v3::SocketOption::STATE_PREBIND,
                           /* expected_num_options */ 3,
                           ListenerComponentFactory::BindType::NoReusePort);
  // First address.
  expectCreateListenSocket(envoy::config::core::v3::SocketOption::STATE_PREBIND,
                           /* expected_num_options */ 0,
                           ListenerComponentFactory::BindType::NoReusePort);

  // Second address' prebind options.
  expectSetsockopt(
      /* expected_sockopt_level */ 11,
      /* expected_sockopt_name */ 12,
      /* expected_value */ 13);
  // Second address' bind options.
  expectSetsockopt(
      /* expected_sockopt_level */ 14,
      /* expected_sockopt_name */ 15,
      /* expected_value */ 16);
  addOrUpdateListener(listener);
  EXPECT_EQ(1U, manager_->listeners().size());
}

// This test relies on linux-only code, and a linux-only name IPPROTO_MPTCP
#if defined(__linux__)
TEST_P(ListenerManagerImplWithRealFiltersTest, Mptcp) {
  envoy::config::listener::v3::Listener listener = parseListenerFromV3Yaml(R"EOF(
      name: mptcp-udp
      enable_mptcp: true
      address:
        socket_address:
          address: 127.0.0.1
          port_value: 1111
      filter_chains:
      - filters: []
        name: foo
    )EOF");

  ListenerHandle* listener_foo = expectListenerCreate(false, true);

  EXPECT_CALL(os_sys_calls_, supportsMptcp()).WillOnce(Return(true));

  // Filter chain check for supported IP family.
  EXPECT_CALL(os_sys_calls_, socket(_, _, 0))
      .WillRepeatedly(Return(Api::SysCallSocketResult{5, 0}));

  // Actual creation of the listening socket.
  EXPECT_CALL(os_sys_calls_, socket(AF_INET, _, IPPROTO_MPTCP))
      .WillOnce(Return(Api::SysCallSocketResult{5, 0}));

  ON_CALL(os_sys_calls_, close(_)).WillByDefault(Return(Api::SysCallIntResult{0, 0}));

  ProdListenerComponentFactory real_listener_factory(server_);

  Network::SocketCreationOptions creation_options;
  creation_options.mptcp_enabled_ = true;

  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, default_bind_type, creation_options, 0))
      .WillOnce([&real_listener_factory](const Network::Address::InstanceConstSharedPtr& address,
                                         Network::Socket::Type socket_type,
                                         const Network::Socket::OptionsSharedPtr& options,
                                         ListenerComponentFactory::BindType bind_type,
                                         const Network::SocketCreationOptions& creation_options,
                                         uint32_t worker_index) {
        return real_listener_factory.createListenSocket(address, socket_type, options, bind_type,
                                                        creation_options, worker_index);
      });

  EXPECT_TRUE(addOrUpdateListener(listener));
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);
  EXPECT_CALL(*listener_foo, onDestroy());
}
#endif

TEST_P(ListenerManagerImplWithRealFiltersTest, MptcpOnUdp) {
  envoy::config::listener::v3::Listener listener = parseListenerFromV3Yaml(R"EOF(
      name: mptcp-udp
      enable_mptcp: true
      address:
        socket_address:
          address: 127.0.0.1
          port_value: 1111
          protocol: UDP
      filter_chains:
      - filters: []
        name: foo
    )EOF");
  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(listener), EnvoyException,
                            "listener mptcp-udp: enable_mptcp can only be used with TCP listeners");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, NoBindToPortOnUdp) {
  envoy::config::listener::v3::Listener listener = parseListenerFromV3Yaml(R"EOF(
      name: udp-no-bind
      bind_to_port: false
      address:
        socket_address:
          address: 127.0.0.1
          port_value: 1111
          protocol: UDP
      filter_chains:
      - filters: []
        name: foo
    )EOF");
  EXPECT_THROW_WITH_MESSAGE(
      addOrUpdateListener(listener), EnvoyException,
      "listener udp-no-bind: bind_to_port: false is not supported for UDP listeners");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, NoBindToPortOnQuic) {
  envoy::config::listener::v3::Listener listener = parseListenerFromV3Yaml(R"EOF(
      name: quic-no-bind
      bind_to_port: false
      udp_listener_config:
        quic_options: {}
      address:
        socket_address:
          address: 127.0.0.1
          port_value: 1111
          protocol: UDP
      filter_chains:
      - filters: []
        name: foo
    )EOF");
  EXPECT_THROW_WITH_MESSAGE(
      addOrUpdateListener(listener), EnvoyException,
      "listener quic-no-bind: bind_to_port: false is not supported for UDP listeners");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, MptcpOnUnixDomainSocket) {
  envoy::config::listener::v3::Listener listener = parseListenerFromV3Yaml(R"EOF(
      name: mptcp-udp
      enable_mptcp: true
      address:
        pipe:
          path: /path
      filter_chains:
      - filters: []
        name: foo
    )EOF");
  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(listener), EnvoyException,
                            "listener mptcp-udp: enable_mptcp can only be used with IP addresses");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, MptcpNotSupported) {
  envoy::config::listener::v3::Listener listener = parseListenerFromV3Yaml(R"EOF(
      name: mptcp-udp
      enable_mptcp: true
      address:
        socket_address:
          address: 127.0.0.1
          port_value: 1111
      filter_chains:
      - filters: []
        name: foo
    )EOF");
  EXPECT_CALL(os_sys_calls_, supportsMptcp()).WillOnce(Return(false));
  EXPECT_THROW_WITH_MESSAGE(
      addOrUpdateListener(listener), EnvoyException,
      "listener mptcp-udp: enable_mptcp is set but MPTCP is not supported by the operating system");
}

// Test that hasCompatibleAddress returns false if network namespace is different.
TEST_P(ListenerManagerImplTest, HasCompatibleAddressWithNetNs) {
  const std::string yaml_config1 = R"EOF(
name: listener_0
address:
  socket_address:
    address: 127.0.0.1
    port_value: 10001
    network_namespace_filepath: "/var/run/netns/ns1"
filter_chains: {}
)EOF";

  const std::string yaml_config2 = R"EOF(
name: listener_0
address:
  socket_address:
    address: 127.0.0.1
    port_value: 10001
    network_namespace_filepath: "/var/run/netns/ns2"
filter_chains: {}
)EOF";

  const std::string yaml_config3 = R"EOF(
name: listener_0
address:
  socket_address:
    address: 127.0.0.1
    port_value: 10001
    network_namespace_filepath: "/var/run/netns/ns1"
filter_chains: {}
)EOF";

  envoy::config::listener::v3::Listener config1 =
      TestUtility::parseYaml<envoy::config::listener::v3::Listener>(yaml_config1);
  envoy::config::listener::v3::Listener config2 =
      TestUtility::parseYaml<envoy::config::listener::v3::Listener>(yaml_config2);
  envoy::config::listener::v3::Listener config3 =
      TestUtility::parseYaml<envoy::config::listener::v3::Listener>(yaml_config3);

  auto listener1 = ListenerImpl::create(config1, "", *manager_, config1.name(), false, false,
                                        MessageUtil::hash(config1), /*serialized_hash=*/0);
  ASSERT_OK(listener1);
  auto listener2 = ListenerImpl::create(config2, "", *manager_, config2.name(), false, false,
                                        MessageUtil::hash(config2), /*serialized_hash=*/0);
  ASSERT_OK(listener2);
  auto listener3 = ListenerImpl::create(config3, "", *manager_, config3.name(), false, false,
                                        MessageUtil::hash(config3), /*serialized_hash=*/0);
  ASSERT_OK(listener3);

  EXPECT_FALSE(listener1.value()->hasCompatibleAddress(*(listener2.value())));
  EXPECT_TRUE(listener1.value()->hasCompatibleAddress(*(listener3.value())));
}

TEST_P(ListenerManagerImplTest, HasCompatibleAddressComparesIpv6V6only) {
  auto create = [this](const std::string& ip, bool ipv4_compat, bool reuse_port) {
    const std::string yaml = fmt::format(R"EOF(
name: listener_0
address:
  socket_address:
    address: "{}"
    port_value: 10001
    ipv4_compat: {}
enable_reuse_port: {}
filter_chains: {{}}
)EOF",
                                         ip, ipv4_compat, reuse_port);
    envoy::config::listener::v3::Listener config =
        TestUtility::parseYaml<envoy::config::listener::v3::Listener>(yaml);
    auto listener = ListenerImpl::create(config, "", *manager_, config.name(), false, false,
                                         MessageUtil::hash(config), /*serialized_hash=*/0);
    EXPECT_OK(listener);
    return std::move(listener.value());
  };

  // Without reuse port a new socket cannot bind beside the old one, so the listener keeps it.
  EXPECT_TRUE(create("::", true, false)->hasCompatibleAddress(*create("::", false, false)));

#ifdef __linux__
  auto dual_stack = create("::", true, true);
  auto v6only = create("::", false, true);
  auto other_v6only = create("::", false, true);

  // A bound socket keeps its IPV6_V6ONLY mode, so a flip of ipv4_compat needs new sockets.
  EXPECT_FALSE(dual_stack->hasCompatibleAddress(*v6only));
  EXPECT_FALSE(v6only->hasCompatibleAddress(*dual_stack));
  EXPECT_TRUE(v6only->hasCompatibleAddress(*other_v6only));
  // Reuse port binds a new socket beside the old one only when both sockets set it.
  EXPECT_TRUE(dual_stack->hasCompatibleAddress(*create("::", false, false)));
  EXPECT_TRUE(create("::", true, false)->hasCompatibleAddress(*v6only));

  // A UDP listener keeps its sockets, which keep receiving through the drain.
  auto create_udp = [this](bool ipv4_compat) {
    envoy::config::listener::v3::Listener config =
        TestUtility::parseYaml<envoy::config::listener::v3::Listener>(fmt::format(R"EOF(
name: listener_0
address:
  socket_address: {{ protocol: UDP, address: "::", port_value: 10001, ipv4_compat: {} }}
enable_reuse_port: true
)EOF",
                                                                                  ipv4_compat));
    auto listener = ListenerImpl::create(config, "", *manager_, config.name(), false, false,
                                         MessageUtil::hash(config), /*serialized_hash=*/0);
    EXPECT_OK(listener);
    return std::move(listener.value());
  };
  EXPECT_TRUE(create_udp(true)->hasCompatibleAddress(*create_udp(false)));

  // The socket_options that set IPV6_V6ONLY decide the mode of both sockets.
  auto create_with_option = [this](bool ipv4_compat) {
    envoy::config::listener::v3::Listener config =
        TestUtility::parseYaml<envoy::config::listener::v3::Listener>(
            fmt::format(R"EOF(
name: listener_0
address:
  socket_address: {{ address: "::", port_value: 10001, ipv4_compat: {} }}
enable_reuse_port: true
socket_options:
- {{ level: {}, name: {}, int_value: 0 }}
filter_chains: {{}}
)EOF",
                        ipv4_compat, static_cast<int>(IPPROTO_IPV6), IPV6_V6ONLY));
    auto listener = ListenerImpl::create(config, "", *manager_, config.name(), false, false,
                                         MessageUtil::hash(config), /*serialized_hash=*/0);
    EXPECT_OK(listener);
    return std::move(listener.value());
  };
  EXPECT_TRUE(create_with_option(true)->hasCompatibleAddress(*create_with_option(false)));

  // An option for another socket type or IP version does not apply to the socket, while one for
  // stream sockets or IPv6 does.
  for (const auto& [scope, applies] : std::vector<std::pair<absl::string_view, bool>>{
           {"type: { datagram: {} }", false},
           {"ip_version: SOCKET_IP_VERSION_IPV4", false},
           {"type: { stream: {} }", true},
           {"type: { stream: {}, datagram: {} }", true},
           {"ip_version: SOCKET_IP_VERSION_IPV6", true}}) {
    auto create_with_scoped_option = [this, scope](bool ipv4_compat) {
      envoy::config::listener::v3::Listener config =
          TestUtility::parseYaml<envoy::config::listener::v3::Listener>(
              fmt::format(R"EOF(
name: listener_0
address:
  socket_address: {{ address: "::", port_value: 10001, ipv4_compat: {} }}
enable_reuse_port: true
socket_options:
- {{ level: {}, name: {}, int_value: 0, {} }}
filter_chains: {{}}
)EOF",
                          ipv4_compat, static_cast<int>(IPPROTO_IPV6), IPV6_V6ONLY, scope));
      auto listener = ListenerImpl::create(config, "", *manager_, config.name(), false, false,
                                           MessageUtil::hash(config), /*serialized_hash=*/0);
      EXPECT_OK(listener);
      return std::move(listener.value());
    };
    EXPECT_EQ(applies, create_with_scoped_option(true)->hasCompatibleAddress(
                           *create_with_scoped_option(false)))
        << scope;
  }

  // The socket_options of an additional address decide the mode of its sockets alone.
  auto create_with_additional_option = [this](bool ipv4_compat, bool additional_ipv4_compat) {
    envoy::config::listener::v3::Listener config =
        TestUtility::parseYaml<envoy::config::listener::v3::Listener>(fmt::format(
            R"EOF(
name: listener_0
address:
  socket_address: {{ address: "::", port_value: 10001, ipv4_compat: {} }}
additional_addresses:
- address:
    socket_address: {{ address: "::", port_value: 10002, ipv4_compat: {} }}
  socket_options:
    socket_options:
    - {{ level: {}, name: {}, int_value: 0 }}
enable_reuse_port: true
filter_chains: {{}}
)EOF",
            ipv4_compat, additional_ipv4_compat, static_cast<int>(IPPROTO_IPV6), IPV6_V6ONLY));
    auto listener = ListenerImpl::create(config, "", *manager_, config.name(), false, false,
                                         MessageUtil::hash(config), /*serialized_hash=*/0);
    EXPECT_OK(listener);
    return std::move(listener.value());
  };
  EXPECT_TRUE(create_with_additional_option(false, true)
                  ->hasCompatibleAddress(*create_with_additional_option(false, false)));
  EXPECT_FALSE(create_with_additional_option(true, false)
                   ->hasCompatibleAddress(*create_with_additional_option(false, false)));

  // An additional address without socket_options of its own takes those of the listener, and one
  // with an empty list of its own takes none.
  auto create_with_listener_option = [this](bool additional_ipv4_compat, bool own_options) {
    envoy::config::listener::v3::Listener config =
        TestUtility::parseYaml<envoy::config::listener::v3::Listener>(fmt::format(
            R"EOF(
name: listener_0
address:
  socket_address: {{ address: "::", port_value: 10001 }}
additional_addresses:
- address:
    socket_address: {{ address: "::", port_value: 10002, ipv4_compat: {} }}
  {}
socket_options:
- {{ level: {}, name: {}, int_value: 0 }}
enable_reuse_port: true
filter_chains: {{}}
)EOF",
            additional_ipv4_compat, own_options ? "socket_options: {}" : "",
            static_cast<int>(IPPROTO_IPV6), IPV6_V6ONLY));
    auto listener = ListenerImpl::create(config, "", *manager_, config.name(), false, false,
                                         MessageUtil::hash(config), /*serialized_hash=*/0);
    EXPECT_OK(listener);
    return std::move(listener.value());
  };
  EXPECT_TRUE(create_with_listener_option(true, false)
                  ->hasCompatibleAddress(*create_with_listener_option(false, false)));
  EXPECT_FALSE(create_with_listener_option(true, true)
                   ->hasCompatibleAddress(*create_with_listener_option(false, true)));

  // A socket bound to an IPv4-mapped address accepts only that address whatever its mode.
  EXPECT_TRUE(create("::ffff:10.0.0.1", true, true)
                  ->hasCompatibleAddress(*create("::ffff:10.0.0.1", false, true)));

  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.listener_socket_reuse_compares_v6only", "false"}});
  EXPECT_TRUE(dual_stack->hasCompatibleAddress(*v6only));
#endif
}

// A listener that does not bind holds no socket, so a flip of ipv4_compat keeps its addresses
// compatible.
TEST_P(ListenerManagerImplTest, HasCompatibleAddressIgnoresV6onlyWithoutBind) {
  auto create = [this](bool ipv4_compat) {
    const std::string yaml = fmt::format(R"EOF(
name: listener_0
address:
  socket_address:
    address: "::"
    port_value: 10001
    ipv4_compat: {}
bind_to_port: false
filter_chains: {{}}
)EOF",
                                         ipv4_compat);
    envoy::config::listener::v3::Listener config =
        TestUtility::parseYaml<envoy::config::listener::v3::Listener>(yaml);
    auto listener = ListenerImpl::create(config, "", *manager_, config.name(), false, false,
                                         MessageUtil::hash(config), /*serialized_hash=*/0);
    EXPECT_OK(listener);
    return std::move(listener.value());
  };
  EXPECT_TRUE(create(true)->hasCompatibleAddress(*create(false)));
}

#ifdef __linux__
// An update that only flips ipv4_compat opens a new socket instead of cloning the bound one.
TEST_P(ListenerManagerImplTest, UpdateListenerWithIpv4CompatChange) {
  const std::string listener_origin = R"EOF(
name: foo
address:
  socket_address:
    address: "::"
    port_value: 1234
enable_reuse_port: true
filter_chains:
- filters: []
  )EOF";

  const std::string listener_updated = R"EOF(
name: foo
address:
  socket_address:
    address: "::"
    port_value: 1234
    ipv4_compat: true
enable_reuse_port: true
filter_chains:
- filters: []
  )EOF";
  testListenerUpdateWithSocketOptionsChange(listener_origin, listener_updated);
}
#endif

// Without reuse port the new socket of an update that only flips ipv4_compat could not bind while
// the old socket listens, so the update keeps the old socket and warns.
TEST_P(ListenerManagerImplTest, UpdateListenerWithIpv4CompatChangeWithoutReusePort) {
  const std::string listener_origin = R"EOF(
name: foo
address:
  socket_address:
    address: "::"
    port_value: 1234
enable_reuse_port: false
filter_chains:
- filters: []
  )EOF";

  const std::string listener_updated = R"EOF(
name: foo
address:
  socket_address:
    address: "::"
    port_value: 1234
    ipv4_compat: true
enable_reuse_port: false
filter_chains:
- filters: []
  )EOF";

  InSequence s;
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  setSocketModes(*listener_factory_.socket_, /*v6only=*/true, /*reuse_port=*/false);
  ListenerHandle* listener_origin_handle = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::NoReusePort, _, 0));
  EXPECT_CALL(listener_origin_handle->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_origin)));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_origin_handle->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(1UL, manager_->listeners().size());

  ListenerHandle* listener_updated_handle = expectListenerCreate(true, true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(listener_updated_handle->target_, initialize());
  EXPECT_LOG_CONTAINS("warn",
                      "listener 'foo' keeps the socket for address [::]:1234, whose IPV6_V6ONLY "
                      "mode differs from the ipv4_compat of the listener",
                      EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_updated))));
  EXPECT_EQ(1UL, manager_->listeners(ListenerManager::WARMING).size());
  EXPECT_EQ(1UL, manager_->listeners(ListenerManager::ACTIVE).size());

  EXPECT_CALL(*listener_updated_handle, onDestroy());
  EXPECT_CALL(*listener_origin_handle, onDestroy());
}

// Without reuse port a listener added back while the listener it replaced drains clones the
// draining sockets whatever their IPV6_V6ONLY mode, since a new socket could not bind beside them.
TEST_P(ListenerManagerImplTest, AddDrainingListenerWithIpv4CompatChangeWithoutReusePort) {
  testAddDrainingListenerWithIpv4CompatChange(/*reuse_port=*/false, /*socket_reuses_port=*/false);
}

// The socket_options of a listener that set IPV6_V6ONLY decide the mode of its sockets, so an
// update that keeps such a socket warns nothing whatever the ipv4_compat.
TEST_P(ListenerManagerImplTest, UpdateListenerWithV6onlySocketOptionWarnsNothing) {
  constexpr absl::string_view listener_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: "::"
    port_value: 1234
enable_reuse_port: false
per_connection_buffer_limit_bytes: {}
socket_options:
- level: {}
  name: {}
  int_value: 0
filter_chains:
- filters: []
  )EOF";

  InSequence s;
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  setSocketModes(*listener_factory_.socket_, /*v6only=*/false, /*reuse_port=*/false);
  ListenerHandle* listener_origin_handle = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::NoReusePort, _, 0));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(
      fmt::format(listener_yaml, 1024, static_cast<int>(IPPROTO_IPV6), IPV6_V6ONLY))));
  worker_->callAddCompletion();

  ListenerHandle* listener_updated_handle = expectListenerCreate(false, true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_origin_handle->drain_manager_,
              startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_LOG_NOT_CONTAINS("warn", "IPV6_V6ONLY mode differs",
                          EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(fmt::format(
                              listener_yaml, 2048, static_cast<int>(IPPROTO_IPV6), IPV6_V6ONLY)))));
  worker_->callAddCompletion();

  EXPECT_CALL(*listener_origin_handle, onDestroy());
  EXPECT_CALL(*listener_updated_handle, onDestroy());
}

// With the runtime guard off an update keeps a socket of another mode and warns nothing, as before.
TEST_P(ListenerManagerImplTest, UpdateListenerWithIpv4CompatChangeWhenGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.listener_socket_reuse_compares_v6only", "false"}});
  constexpr absl::string_view listener_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: "::"
    port_value: 1234
    ipv4_compat: {}
filter_chains:
- filters: []
  )EOF";

  InSequence s;
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  setSocketModes(*listener_factory_.socket_, /*v6only=*/true, /*reuse_port=*/true);
  ListenerHandle* listener_origin_handle = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(fmt::format(listener_yaml, false))));
  worker_->callAddCompletion();

  ListenerHandle* listener_updated_handle = expectListenerCreate(false, true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_origin_handle->drain_manager_,
              startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_LOG_NOT_CONTAINS(
      "warn", "IPV6_V6ONLY mode differs",
      EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(fmt::format(listener_yaml, true)))));
  worker_->callAddCompletion();

  EXPECT_CALL(*listener_origin_handle, onDestroy());
  EXPECT_CALL(*listener_updated_handle, onDestroy());
}

// Without reuse port an update keeps the socket an earlier listener bound, so an update whose
// ipv4_compat matches the mode of that socket warns nothing, whatever the config it replaces.
TEST_P(ListenerManagerImplTest, UpdateListenerToModeOfKeptSocketWithoutReusePort) {
  constexpr absl::string_view listener_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: "::"
    port_value: 1234
    ipv4_compat: {}
enable_reuse_port: false
per_connection_buffer_limit_bytes: {}
filter_chains:
- filters: []
  )EOF";

  InSequence s;
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // The listener with ipv4_compat keeps a socket that an earlier listener bound as v6only.
  setSocketModes(*listener_factory_.socket_, /*v6only=*/true, /*reuse_port=*/false);
  ListenerHandle* listener_origin_handle = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::NoReusePort, _, 0));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(fmt::format(listener_yaml, true, 1024))));
  worker_->callAddCompletion();

  ListenerHandle* listener_updated_handle = expectListenerCreate(false, true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_origin_handle->drain_manager_,
              startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_LOG_NOT_CONTAINS("warn", "IPV6_V6ONLY mode differs",
                          EXPECT_TRUE(addOrUpdateListener(
                              parseListenerFromV3Yaml(fmt::format(listener_yaml, false, 2048)))));
  worker_->callAddCompletion();

  EXPECT_CALL(*listener_origin_handle, onDestroy());
  EXPECT_CALL(*listener_updated_handle, onDestroy());
}

// An update that makes a listener on `::` bind clones the sockets of the listener that did not
// bind, as it did before the mode check, and those sockets have no handle. Neither that update nor
// a later one that flips ipv4_compat reads an option of them.
TEST_P(ListenerManagerImplTest, UpdateListenerToBindOnAnyAddressReadsNoSocketMode) {
  constexpr absl::string_view listener_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: "::"
    port_value: 1234
    ipv4_compat: {}
bind_to_port: {}
filter_chains:
- filters: []
  )EOF";
  // A clone of the socket without a handle has none either.
  auto socket_without_handle = []() {
    auto socket = std::make_unique<NiceMock<Network::MockListenSocket>>();
    ON_CALL(testing::Const(*socket), isOpen()).WillByDefault(Return(false));
    EXPECT_CALL(*socket, ioHandle()).Times(0);
    return socket;
  };

  auto sequence = std::make_unique<InSequence>();
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // The socket of a listener that does not bind is not open and has no handle.
  ON_CALL(testing::Const(*listener_factory_.socket_), isOpen()).WillByDefault(Return(false));
  EXPECT_CALL(*listener_factory_.socket_, ioHandle()).Times(0);
  ListenerHandle* listener_origin_handle = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::NoBind, _, 0));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(
      addOrUpdateListener(parseListenerFromV3Yaml(fmt::format(listener_yaml, false, false))));
  worker_->callAddCompletion();

  ListenerHandle* listener_bound_handle = expectListenerCreate(false, true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate()).WillOnce(socket_without_handle);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_origin_handle->drain_manager_,
              startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(
      addOrUpdateListener(parseListenerFromV3Yaml(fmt::format(listener_yaml, false, true))));
  worker_->callAddCompletion();

  // The listener that binds keeps the clones, whose reuse port cannot be read.
  ListenerHandle* listener_flipped_handle = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, _, _, _)).Times(0);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_bound_handle->drain_manager_,
              startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(fmt::format(listener_yaml, true, true))));
  worker_->callAddCompletion();

  // The listeners are not destroyed in the order they were created.
  sequence.reset();
  EXPECT_CALL(*listener_origin_handle, onDestroy());
  EXPECT_CALL(*listener_bound_handle, onDestroy());
  EXPECT_CALL(*listener_flipped_handle, onDestroy());
}

#ifdef __linux__
// A listener with reuse port can hold a socket without SO_REUSEPORT, such as one cloned from a
// draining listener without reuse port. A new socket could not bind beside it, so an update that
// only flips ipv4_compat keeps it and warns.
TEST_P(ListenerManagerImplTest, UpdateListenerWithIpv4CompatChangeKeepsSocketWithoutSoReuseport) {
  constexpr absl::string_view listener_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: "::"
    port_value: 1234
    ipv4_compat: {}
enable_reuse_port: true
filter_chains:
- filters: []
  )EOF";

  InSequence s;
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  setSocketModes(*listener_factory_.socket_, /*v6only=*/true, /*reuse_port=*/false);
  ListenerHandle* listener_origin_handle = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, _, _, ListenerComponentFactory::BindType::ReusePort, _, 0));
  EXPECT_CALL(listener_origin_handle->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(fmt::format(listener_yaml, false))));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_origin_handle->target_.ready();
  worker_->callAddCompletion();

  ListenerHandle* listener_updated_handle = expectListenerCreate(true, true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(listener_updated_handle->target_, initialize());
  EXPECT_LOG_CONTAINS(
      "warn",
      "listener 'foo' keeps the socket for address [::]:1234, whose IPV6_V6ONLY mode differs from "
      "the ipv4_compat of the listener",
      EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(fmt::format(listener_yaml, true)))));

  EXPECT_CALL(*listener_updated_handle, onDestroy());
  EXPECT_CALL(*listener_origin_handle, onDestroy());
}

// With reuse port a listener added back while the listener it replaced drains opens new sockets
// when the IPV6_V6ONLY mode of the draining sockets differs from its ipv4_compat.
TEST_P(ListenerManagerImplTest, AddDrainingListenerWithIpv4CompatChange) {
  testAddDrainingListenerWithIpv4CompatChange(/*reuse_port=*/true, /*socket_reuses_port=*/true);
}

// A draining socket without SO_REUSEPORT, such as one cloned from a listener without reuse port,
// keeps a listener with reuse port from binding a new socket beside it.
TEST_P(ListenerManagerImplTest,
       AddDrainingListenerWithIpv4CompatChangeKeepsSocketWithoutSoReuseport) {
  testAddDrainingListenerWithIpv4CompatChange(/*reuse_port=*/true, /*socket_reuses_port=*/false);
}
#endif

// Set the resolver to the default IP resolver. The address resolver logic is unit tested in
// resolver_impl_test.cc.
TEST_P(ListenerManagerImplWithRealFiltersTest, AddressResolver) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    name: AddressResolverdListener
    address:
      socket_address: { address: 127.0.0.1, port_value: 1111, resolver_name: envoy.mock.resolver }
    filter_chains:
    - filters: []
      name: foo
  )EOF",
                                                       Network::Address::IpVersion::v4);

  NiceMock<Network::MockAddressResolver> mock_resolver;
  EXPECT_CALL(mock_resolver, resolve(_))
      .Times(2)
      .WillRepeatedly(
          Return(Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 1111, false)));
  Registry::InjectFactory<Network::Address::Resolver> register_resolver(mock_resolver);

  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, CRLFilename) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    filter_chains:
    - name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
            validation_context:
              trusted_ca: { filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem" }
              crl: { filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.crl" }
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, CRLInline) {
  const std::string crl = TestEnvironment::readFileToStringForTest(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.crl"));
  const std::string yaml = TestEnvironment::substitute(absl::StrCat(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    filter_chains:
    - name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
            validation_context:
              trusted_ca: { filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem" }
              crl: { inline_string: ")EOF",
                                                                    absl::CEscape(crl), R"EOF(" }
  )EOF"),
                                                       Network::Address::IpVersion::v4);

  EXPECT_CALL(server_.api_.random_, uuid());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, InvalidCRLInline) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    filter_chains:
    - name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
            validation_context:
              trusted_ca: { filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem" }
              crl: { inline_string: "-----BEGIN X509 CRL-----\nTOTALLY_NOT_A_CRL_HERE\n-----END X509 CRL-----\n" }
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                            "Failed to load CRL from <inline>");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, CRLWithNoCA) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    filter_chains:
    - name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
            validation_context:
              crl: { filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.crl" }
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_THROW_WITH_REGEX(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                          "^Failed to load CRL from .* without trusted CA$");
}

TEST_P(ListenerManagerImplWithRealFiltersTest, VerifySanWithNoCA) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    filter_chains:
    - name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
            validation_context:
              match_subject_alt_names:
                 exact: "spiffe://lyft.com/testclient"
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                            "SAN-based verification of peer certificates without trusted CA "
                            "is insecure and not allowed");
}

// Disabling certificate expiration checks only makes sense with a trusted CA.
TEST_P(ListenerManagerImplWithRealFiltersTest, VerifyIgnoreExpirationWithNoCA) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    filter_chains:
    - name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }
            validation_context:
              allow_expired_certificate: true
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)), EnvoyException,
                            "Certificate validity period is always ignored without trusted CA");
}

// Verify that with a CA, expired certificates are allowed.
TEST_P(ListenerManagerImplWithRealFiltersTest, VerifyIgnoreExpirationWithCA) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    filter_chains:
    - name: foo
      transport_socket:
        name: tls
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.DownstreamTlsContext
          common_tls_context:
            tls_certificates:
              - certificate_chain: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem" }
                private_key: { filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem" }

            validation_context:
              trusted_ca: { filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem" }
              allow_expired_certificate: true
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_NO_THROW(addOrUpdateListener(parseListenerFromV3Yaml(yaml)));
}

// Validate that dispatcher stats prefix is set correctly when enabled.
TEST_P(ListenerManagerImplWithDispatcherStatsTest, DispatherStatsWithCorrectPrefix) {
  EXPECT_CALL(*worker_, start(_, _, _));
  EXPECT_CALL(*worker_, initializeStats(_));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
}

TEST_P(ListenerManagerImplWithRealFiltersTest, ApiListener) {
  const std::string yaml = R"EOF(
name: test_api_listener
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
api_listener:
  api_listener:
    "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager
    stat_prefix: hcm
    route_config:
      name: api_router
      virtual_hosts:
        - name: api
          domains:
            - "*"
          routes:
            - match:
                prefix: "/"
              route:
                cluster: dynamic_forward_proxy_cluster
  )EOF";

  server_.server_factory_context_->cluster_manager_.initializeClusters(
      {"dynamic_forward_proxy_cluster"}, {});
  ASSERT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(yaml), "", false));
  EXPECT_EQ(0U, manager_->listeners().size());
  ASSERT_TRUE(manager_->apiListener().has_value());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, ApiListenerNotAllowedAddedViaApi) {
  const std::string yaml = R"EOF(
name: test_api_listener
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
api_listener:
  api_listener:
    "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager
    stat_prefix: hcm
    route_config:
      name: api_router
      virtual_hosts:
        - name: api
          domains:
            - "*"
          routes:
            - match:
                prefix: "/"
              route:
                cluster: dynamic_forward_proxy_cluster
  )EOF";

  ASSERT_FALSE(addOrUpdateListener(parseListenerFromV3Yaml(yaml)));
  EXPECT_EQ(0U, manager_->listeners().size());
  ASSERT_FALSE(manager_->apiListener().has_value());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, ApiListenerOnlyOneApiListener) {
  const std::string yaml = R"EOF(
name: test_api_listener
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
api_listener:
  api_listener:
    "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager
    stat_prefix: hcm
    route_config:
      name: api_router
      virtual_hosts:
        - name: api
          domains:
            - "*"
          routes:
            - match:
                prefix: "/"
              route:
                cluster: dynamic_forward_proxy_cluster
  )EOF";

  const std::string yaml2 = R"EOF(
name: test_api_listener_2
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
api_listener:
  api_listener:
    "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager
    stat_prefix: hcm
    route_config:
      name: api_router
      virtual_hosts:
        - name: api
          domains:
            - "*"
          routes:
            - match:
                prefix: "/"
              route:
                cluster: dynamic_forward_proxy_cluster
  )EOF";

  server_.server_factory_context_->cluster_manager_.initializeClusters(
      {"dynamic_forward_proxy_cluster"}, {});
  ASSERT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(yaml), "", false));
  EXPECT_EQ(0U, manager_->listeners().size());
  ASSERT_TRUE(manager_->apiListener().has_value());
  EXPECT_EQ("test_api_listener", manager_->apiListener()->name());

  // Only one ApiListener is added.
  ASSERT_FALSE(addOrUpdateListener(parseListenerFromV3Yaml(yaml), "", false));
  EXPECT_EQ(0U, manager_->listeners().size());
  // The original ApiListener is there.
  ASSERT_TRUE(manager_->apiListener().has_value());
  EXPECT_EQ("test_api_listener", manager_->apiListener()->name());
}

TEST_P(ListenerManagerImplWithRealFiltersWorkerRoutingTest, AddOrUpdateInternalListener) {
  if (use_matcher_) {
    GTEST_SKIP() << "Filter chain match is auto-inserted in the config dump";
  }
  time_system_.setSystemTime(std::chrono::milliseconds(1001001001001));

  InSequence s;

  auto* lds_api = new MockLdsApi();
  EXPECT_CALL(listener_factory_, createLdsApi_(_, _)).WillOnce(Return(lds_api));
  envoy::config::core::v3::ConfigSource lds_config;
  manager_->createLdsApi(lds_config, nullptr);

  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return(""));
  checkConfigDump(R"EOF(
static_listeners:
)EOF");

  // Add foo listener.
  const std::string listener_foo_yaml = R"EOF(
name: test_internal_listener
internal_listener: {}
filter_chains:
- filters: []
  name: foo
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml), "version1", true));
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);
  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return("version1"));
  checkConfigDump(R"EOF(
version_info: version1
static_listeners:
dynamic_listeners:
  - name: test_internal_listener
    warming_state:
      version_info: version1
      listener:
        "@type": type.googleapis.com/envoy.config.listener.v3.Listener
        name: test_internal_listener
        internal_listener: {}
        filter_chains:
        - filters: []
          name: foo
      last_updated:
        seconds: 1001001001
        nanos: 1000000
)EOF");

  // Update duplicate should be a NOP.
  EXPECT_FALSE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  // Update foo listener. Should share socket.
  const std::string listener_foo_update1_yaml = R"EOF(
name: test_internal_listener
internal_listener: {}
filter_chains:
- filters: []
  name: foo
per_connection_buffer_limit_bytes: 10
    )EOF";

  time_system_.setSystemTime(std::chrono::milliseconds(2002002002002));

  ListenerHandle* listener_foo_update1 = expectListenerCreate(false, true);
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_TRUE(
      addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml), "version2", true));
  checkStats(__LINE__, 1, 1, 0, 0, 1, 0, 0);
  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return("version2"));
  checkConfigDump(R"EOF(
  version_info: version2
  static_listeners:
  dynamic_listeners:
    - name: test_internal_listener
      warming_state:
        version_info: version2
        listener:
          "@type": type.googleapis.com/envoy.config.listener.v3.Listener
          name: test_internal_listener
          internal_listener: {}
          filter_chains:
          - filters: []
            name: foo
          per_connection_buffer_limit_bytes: 10
        last_updated:
          seconds: 2002002002
          nanos: 2000000
  )EOF");

  // Validate that workers_started stat is zero before calling startWorkers.ok()
  EXPECT_EQ(0, server_.stats_store_
                   .gauge("listener_manager.workers_started", Stats::Gauge::ImportMode::NeverImport)
                   .value());

  // Start workers.
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
  // Validate that workers_started stat is still zero before workers set the status via
  // completion callback.
  EXPECT_EQ(0, server_.stats_store_
                   .gauge("listener_manager.workers_started", Stats::Gauge::ImportMode::NeverImport)
                   .value());
  worker_->callAddCompletion();

  // Validate that workers_started stat is set to 1 after workers have responded with initialization
  // status.
  EXPECT_EQ(1, server_.stats_store_
                   .gauge("listener_manager.workers_started", Stats::Gauge::ImportMode::NeverImport)
                   .value());

  // Update duplicate should be a NOP.
  EXPECT_FALSE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml)));
  checkStats(__LINE__, 1, 1, 0, 0, 1, 0, 0);

  time_system_.setSystemTime(std::chrono::milliseconds(3003003003003));

  // Update foo. Should go into warming, have an immediate warming callback, and start immediate
  // removal.
  ListenerHandle* listener_foo_update2 = expectListenerCreate(false, true);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_foo_update1->drain_manager_,
              startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml), "version3", true));
  worker_->callAddCompletion();
  checkStats(__LINE__, 1, 2, 0, 0, 1, 1, 0);
  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return("version3"));
  checkConfigDump(R"EOF(
  version_info: version3
  static_listeners:
  dynamic_listeners:
    - name: test_internal_listener
      active_state:
        version_info: version3
        listener:
          "@type": type.googleapis.com/envoy.config.listener.v3.Listener
          name: test_internal_listener
          internal_listener: {}
          filter_chains:
          - filters: []
            name: foo
        last_updated:
          seconds: 3003003003
          nanos: 3000000
      draining_state:
        version_info: version2
        listener:
          "@type": type.googleapis.com/envoy.config.listener.v3.Listener
          name: test_internal_listener
          internal_listener: {}
          filter_chains:
          - filters: []
            name: foo
          per_connection_buffer_limit_bytes: 10
        last_updated:
          seconds: 2002002002
          nanos: 2000000
  )EOF");

  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo_update1->drain_manager_->drain_sequence_completion_();
  checkStats(__LINE__, 1, 2, 0, 0, 1, 1, 0);
  EXPECT_CALL(*listener_foo_update1, onDestroy());
  worker_->callRemovalCompletion();
  checkStats(__LINE__, 1, 2, 0, 0, 1, 0, 0);

  time_system_.setSystemTime(std::chrono::milliseconds(4004004004004));

  // Add bar listener.
  const std::string listener_bar_yaml = R"EOF(
  name: test_internal_listener_bar
  internal_listener: {}
  filter_chains:
  - filters: []
    name: foo
    )EOF";

  ListenerHandle* listener_bar = expectListenerCreate(false, true);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_bar_yaml), "version4", true));
  EXPECT_EQ(2UL, manager_->listeners().size());
  worker_->callAddCompletion();
  checkStats(__LINE__, 2, 2, 0, 0, 2, 0, 0);

  time_system_.setSystemTime(std::chrono::milliseconds(5005005005005));

  // Add baz listener, this time requiring initializing.
  const std::string listener_baz_yaml = R"EOF(
  name: test_internal_listener_baz
  internal_listener: {}
  filter_chains:
  - filters: []
    name: foo
    )EOF";

  ListenerHandle* listener_baz = expectListenerCreate(true, true);
  EXPECT_CALL(listener_baz->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_baz_yaml), "version5", true));
  EXPECT_EQ(2UL, manager_->listeners().size());
  checkStats(__LINE__, 3, 2, 0, 1, 2, 0, 0);
  EXPECT_CALL(*lds_api, versionInfo()).WillOnce(Return("version5"));
  checkConfigDump(R"EOF(
  version_info: version5
  dynamic_listeners:
    - name: test_internal_listener
      active_state:
        version_info: version3
        listener:
          "@type": type.googleapis.com/envoy.config.listener.v3.Listener
          name: test_internal_listener
          internal_listener: {}
          filter_chains:
          - filters: []
            name: foo
        last_updated:
          seconds: 3003003003
          nanos: 3000000
    - name: test_internal_listener_bar
      active_state:
        version_info: version4
        listener:
          "@type": type.googleapis.com/envoy.config.listener.v3.Listener
          name: test_internal_listener_bar
          internal_listener: {}
          filter_chains:
          - filters: []
            name: foo
        last_updated:
          seconds: 4004004004
          nanos: 4000000
    - name: test_internal_listener_baz
      warming_state:
        version_info: version5
        listener:
          "@type": type.googleapis.com/envoy.config.listener.v3.Listener
          name: test_internal_listener_baz
          internal_listener: {}
          filter_chains:
          - filters: []
            name: foo
        last_updated:
          seconds: 5005005005
          nanos: 5000000
  )EOF");

  // Update a duplicate baz that is currently warming.
  EXPECT_FALSE(addOrUpdateListener(parseListenerFromV3Yaml(listener_baz_yaml)));
  checkStats(__LINE__, 3, 2, 0, 1, 2, 0, 0);

  // Update baz while it is warming.
  const std::string listener_baz_update1_yaml = R"EOF(
  name: test_internal_listener_baz
  internal_listener: {}
  filter_chains:
  - filters:
    - name: fake
      typed_config: {}
    name: foo
    )EOF";

  ListenerHandle* listener_baz_update1 = expectListenerCreate(true, true);
  EXPECT_CALL(*listener_baz, onDestroy()).WillOnce([listener_baz]() -> void {
    // Call the initialize callback during destruction like RDS will.
    listener_baz->target_.ready();
  });
  EXPECT_CALL(listener_baz_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_baz_update1_yaml)));
  EXPECT_EQ(2UL, manager_->listeners().size());
  checkStats(__LINE__, 3, 3, 0, 1, 2, 0, 0);

  // Finish initialization for baz which should make it active.
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_baz_update1->target_.ready();
  EXPECT_EQ(3UL, manager_->listeners().size());
  worker_->callAddCompletion();
  checkStats(__LINE__, 3, 3, 0, 0, 3, 0, 0);

  EXPECT_CALL(*listener_foo_update2, onDestroy());
  EXPECT_CALL(*listener_bar, onDestroy());
  EXPECT_CALL(*listener_baz_update1, onDestroy());
}

TEST_P(ListenerManagerImplTest, StopInplaceWarmingListener) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add foo listener into warming.
  const std::string listener_foo_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  EXPECT_EQ(0, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());

  checkStats(__LINE__, 1, 0, 0, 1, 0, 0, 0);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(1UL, manager_->listeners().size());
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  // Update foo into warming.
  const std::string listener_foo_update1_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters:
  filter_chain_match:
    destination_port: 1234
  )EOF";

  ListenerHandle* listener_foo_update1 = expectListenerOverridden(true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml)));
  EXPECT_EQ(1, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());
  // The in place update keeps the bytes of its own config.
  EXPECT_EQ(HashUtil::xxHash64(MessageUtil::serializeDeterministically(
                parseListenerFromV3Yaml(listener_foo_update1_yaml))),
            dynamic_cast<ListenerImpl&>(manager_->listeners(ListenerManager::WARMING).front().get())
                .serializedConfigHash());

  EXPECT_EQ(1UL, manager_->listeners().size());

  // Stop foo which should remove warming listener.
  EXPECT_CALL(*listener_foo_update1, onDestroy());
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_factory_.socket_, close());
  EXPECT_CALL(*listener_foo, onDestroy());
  manager_->stopListeners(ListenerManager::StopListenersType::InboundOnly, {});
  EXPECT_EQ(1, server_.stats_store_.counter("listener_manager.listener_stopped").value());
}

TEST_P(ListenerManagerImplTest, RemoveInplaceUpdatingListener) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add foo listener into warming.
  const std::string listener_foo_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  EXPECT_EQ(0, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());

  checkStats(__LINE__, 1, 0, 0, 1, 0, 0, 0);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(1UL, manager_->listeners().size());

  // Update foo into warming.
  const std::string listener_foo_update1_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters:
  filter_chain_match:
    destination_port: 1234
  )EOF";

  ListenerHandle* listener_foo_update1 = expectListenerOverridden(true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml)));
  EXPECT_EQ(1, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());

  EXPECT_EQ(1UL, manager_->listeners().size());
  checkStats(__LINE__, 1, 1, 0, 1, 1, 0, 0);

  // Remove foo which should remove both warming and active.
  EXPECT_CALL(*listener_foo_update1, onDestroy());
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_factory_.socket_, close());
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(manager_->removeListener("foo"));
  checkStats(__LINE__, 1, 1, 1, 0, 0, 1, 0);
  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo->drain_manager_->drain_sequence_completion_();
  checkStats(__LINE__, 1, 1, 1, 0, 0, 1, 0);
  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callRemovalCompletion();
  EXPECT_EQ(0UL, manager_->listeners().size());
  checkStats(__LINE__, 1, 1, 1, 0, 0, 0, 0);
}

TEST_P(ListenerManagerImplTest, UpdateInplaceWarmingListener) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add foo listener into warming.
  const std::string listener_foo_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  EXPECT_EQ(0, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());

  checkStats(__LINE__, 1, 0, 0, 1, 0, 0, 0);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(1UL, manager_->listeners().size());

  // Update foo into warming.
  const std::string listener_foo_update1_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters:
  filter_chain_match:
    destination_port: 1234
  )EOF";

  ListenerHandle* listener_foo_update1 = expectListenerOverridden(true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml)));
  EXPECT_EQ(1, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());

  EXPECT_EQ(1UL, manager_->listeners().size());
  checkStats(__LINE__, 1, 1, 0, 1, 1, 0, 0);

  // Listener warmed up.
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_CALL(*listener_foo, onDestroy());
  listener_foo_update1->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(1UL, manager_->listeners().size());

  EXPECT_CALL(*listener_foo_update1, onDestroy());
}

Network::ConnectionDrainEvent
ListenerManagerImplForInPlaceFilterChainUpdateTest::inPlaceUpdateAndCaptureDrainEvent() {
  // Deliberately no InSequence: the caller asserts the content of the drain notification, not the
  // ordering of the surrounding calls.
  EXPECT_CALL(*worker_, start(_, _, _));
  EXPECT_TRUE(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()).ok());

  const std::string listener_foo_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();

  // Update foo in place so its original filter chain begins draining.
  const auto listener_foo_update1_proto = parseListenerFromV3Yaml(R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters:
  filter_chain_match:
    destination_port: 1234
  )EOF");

  ListenerHandle* listener_foo_update1 = expectListenerOverridden(true, listener_foo);
  auto duplicated_socket = new NiceMock<Network::MockListenSocket>();
  EXPECT_CALL(*listener_factory_.socket_, duplicate())
      .WillOnce(Return(ByMove(std::unique_ptr<Network::Socket>(duplicated_socket))));
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(listener_foo_update1_proto));

  // Configure a gradual server drain so that the strategy the filter chain drain picks is visible.
  ON_CALL(server_.options_, drainStrategy()).WillByDefault(Return(Server::DrainStrategy::Gradual));
  ON_CALL(server_.options_, drainTime()).WillByDefault(Return(std::chrono::seconds(600)));

  Network::ConnectionDrainEvent captured;
  // Overrides the AnyNumber() default installed by SetUp().
  EXPECT_CALL(*worker_, onFilterChainDrain(_, _, _))
      .WillOnce([&captured](uint64_t, const std::list<const Network::FilterChain*>&,
                            Network::ConnectionDrainEvent event) { captured = event; });
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  expectIdleCheckTimer(server_.dispatcher_);
  Event::MockTimer* filter_chain_drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*filter_chain_drain_timer, enableTimer(std::chrono::milliseconds(600000), _));
  listener_foo_update1->target_.ready();
  worker_->callAddCompletion();

  // Timer expires, the worker removes the draining filter chains, and once that completes the
  // main thread can destroy the original listener.
  EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
  filter_chain_drain_timer->invokeCallback();
  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callDrainFilterChainsComplete();

  EXPECT_CALL(*listener_foo_update1, onDestroy());
  return captured;
}

// A previous listener version with nothing to drain is released without waiting for the drain
// time.
TEST_P(ListenerManagerImplForInPlaceFilterChainUpdateTest, NothingToDrainReleasesAtOnce) {
  EXPECT_CALL(*worker_, start(_, _, _));
  EXPECT_TRUE(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()).ok());

  const std::string listener_foo_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();

  // The update keeps the original filter chain and adds one, so no filter chain drains.
  const auto listener_foo_update1_proto = parseListenerFromV3Yaml(R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
- filters:
  filter_chain_match:
    destination_port: 1234
  )EOF");

  ListenerHandle* listener_foo_update1 = expectListenerOverridden(true, listener_foo);
  auto duplicated_socket = new NiceMock<Network::MockListenSocket>();
  EXPECT_CALL(*listener_factory_.socket_, duplicate())
      .WillOnce(Return(ByMove(std::unique_ptr<Network::Socket>(duplicated_socket))));
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(listener_foo_update1_proto));

  ON_CALL(server_.options_, drainTime()).WillByDefault(Return(std::chrono::seconds(600)));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  Event::MockTimer* filter_chain_drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*filter_chain_drain_timer, enableTimer(std::chrono::milliseconds(0), _));
  listener_foo_update1->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(0, server_.stats_store_
                   .gauge("listener_manager.total_filter_chains_draining",
                          Stats::Gauge::ImportMode::NeverImport)
                   .value());

  EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
  filter_chain_drain_timer->invokeCallback();
  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callDrainFilterChainsComplete();

  EXPECT_CALL(*listener_foo_update1, onDestroy());
}

// A draining filter chain is notified with the configured server drain strategy.
TEST_P(ListenerManagerImplForInPlaceFilterChainUpdateTest, FilterChainDrainUsesConfiguredStrategy) {
  EXPECT_EQ(Server::DrainStrategy::Gradual, inPlaceUpdateAndCaptureDrainEvent().strategy);
}

// With the guard disabled the configured strategy is ignored and the legacy
// DrainStrategy::Immediate is used instead.
TEST_P(ListenerManagerImplForInPlaceFilterChainUpdateTest,
       FilterChainDrainUsesImmediateStrategyWhenGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.filter_chain_drain_uses_configured_strategy", "false"}});
  EXPECT_EQ(Server::DrainStrategy::Immediate, inPlaceUpdateAndCaptureDrainEvent().strategy);
}

TEST_P(ListenerManagerImplForInPlaceFilterChainUpdateTest, RemoveTheInplaceUpdatingListener) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add foo listener into warming.
  const std::string listener_foo_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  checkStats(__LINE__, 1, 0, 0, 1, 0, 0, 0);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(1UL, manager_->listeners().size());

  // Update foo into warming.
  const auto listener_foo_update1_proto = parseListenerFromV3Yaml(R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters:
  filter_chain_match:
    destination_port: 1234
  )EOF");

  ListenerHandle* listener_foo_update1 = expectListenerOverridden(true, listener_foo);
  auto duplicated_socket = new NiceMock<Network::MockListenSocket>();
  EXPECT_CALL(*listener_factory_.socket_, duplicate())
      .WillOnce(Return(ByMove(std::unique_ptr<Network::Socket>(duplicated_socket))));
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(listener_foo_update1_proto));
  EXPECT_EQ(1UL, manager_->listeners().size());
  EXPECT_EQ(1, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());
  checkStats(__LINE__, 1, 1, 0, 1, 1, 0, 0);

  // The warmed up starts the drain timer.
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  ON_CALL(server_.options_, drainTime()).WillByDefault(Return(std::chrono::seconds(600)));
  Event::MockTimer* filter_chain_drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*filter_chain_drain_timer, enableTimer(std::chrono::milliseconds(600000), _));
  expectIdleCheckTimer(server_.dispatcher_);
  listener_foo_update1->target_.ready();
  // Sub warming and bump draining filter chain.
  checkStats(__LINE__, 1, 1, 0, 0, 1, 0, 1);
  worker_->callAddCompletion();

  auto listener_foo_update2_proto = listener_foo_update1_proto;
  listener_foo_update2_proto.set_traffic_direction(
      ::envoy::config::core::v3::TrafficDirection::OUTBOUND);
  ListenerHandle* listener_foo_update2 = expectListenerCreate(false, true);
  auto duplicated_socket2 =
      expectUpdateToThenDrain(listener_foo_update2_proto, listener_foo_update1, *duplicated_socket);
  // Bump modified.
  checkStats(__LINE__, 1, 2, 0, 0, 1, 0, 1);

  expectRemove(listener_foo_update2_proto, listener_foo_update2, *duplicated_socket2);
  // Bump removed and sub active.
  checkStats(__LINE__, 1, 2, 1, 0, 0, 0, 1);

  // Timer expires, worker close connections if any.
  EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
  filter_chain_drain_timer->invokeCallback();

  // Once worker clean up is done, it's safe for the main thread to remove the original listener.
  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callDrainFilterChainsComplete();
  // Sub draining filter chain.
  checkStats(__LINE__, 1, 2, 1, 0, 0, 0, 0);
}

TEST_P(ListenerManagerImplTest, DrainageDuringInplaceUpdate) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add foo listener into warming.
  const std::string listener_foo_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  checkStats(__LINE__, 1, 0, 0, 1, 0, 0, 0);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(1UL, manager_->listeners().size());

  // Update foo into warming.
  const std::string listener_foo_update1_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters:
  filter_chain_match:
    destination_port: 1234
  )EOF";

  ListenerHandle* listener_foo_update1 = expectListenerOverridden(true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml)));
  EXPECT_EQ(1UL, manager_->listeners().size());
  EXPECT_EQ(1, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());
  checkStats(__LINE__, 1, 1, 0, 1, 1, 0, 0);

  // The warmed up starts the drain timer.
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  ON_CALL(server_.options_, drainTime()).WillByDefault(Return(std::chrono::seconds(600)));
  Event::MockTimer* filter_chain_drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*filter_chain_drain_timer, enableTimer(std::chrono::milliseconds(600000), _));
  expectIdleCheckTimer(server_.dispatcher_);
  listener_foo_update1->target_.ready();
  checkStats(__LINE__, 1, 1, 0, 0, 1, 0, 1);

  // Timer expires, worker close connections if any.
  EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
  filter_chain_drain_timer->invokeCallback();

  // Once worker clean up is done, it's safe for the main thread to remove the original listener.
  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callDrainFilterChainsComplete();
  checkStats(__LINE__, 1, 1, 0, 0, 1, 0, 0);

  EXPECT_CALL(*listener_foo_update1, onDestroy());
}

TEST_P(ListenerManagerImplTest, SharedListenerInfoInInplaceUpdate) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add foo listener into warming.
  const std::string listener_foo_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  checkStats(__LINE__, 1, 0, 0, 1, 0, 0, 0);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(1UL, manager_->listeners().size());

  const auto* listener_foo_info = &manager_->listeners()[0].get().listenerInfo();

  // Update foo into warming.
  const std::string listener_foo_update1_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters:
  filter_chain_match:
    destination_port: 1234
  )EOF";

  ListenerHandle* listener_foo_update1 = expectListenerOverridden(true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml)));
  EXPECT_EQ(1UL, manager_->listeners().size());
  EXPECT_EQ(1, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());
  checkStats(__LINE__, 1, 1, 0, 1, 1, 0, 0);

  const auto* listener_foo_update1_info = &manager_->listeners()[0].get().listenerInfo();

  // The listener info should be the same because the listener info is shared between the
  // new listener and the old listener when doing in place update.
  EXPECT_EQ(listener_foo_info, listener_foo_update1_info);

  EXPECT_CALL(*listener_foo_update1, onDestroy());
  EXPECT_CALL(*listener_foo, onDestroy());
}

TEST_P(ListenerManagerImplTest, ListenSocketFactoryIsClonedFromListenerDrainingFilterChain) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add foo listener.
  const std::string listener_foo_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  checkStats(__LINE__, 1, 0, 0, 1, 0, 0, 0);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(1UL, manager_->listeners().size());

  // Update foo into warming.
  const std::string listener_foo_update1_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters:
  filter_chain_match:
    destination_port: 1234
  )EOF";

  ListenerHandle* listener_foo_update1 = expectListenerOverridden(true, listener_foo);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml)));
  EXPECT_EQ(1UL, manager_->listeners().size());
  EXPECT_EQ(1, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());
  checkStats(__LINE__, 1, 1, 0, 1, 1, 0, 0);

  // The warmed up starts the drain timer.
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  ON_CALL(server_.options_, drainTime()).WillByDefault(Return(std::chrono::seconds(600)));
  Event::MockTimer* filter_chain_drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*filter_chain_drain_timer, enableTimer(std::chrono::milliseconds(600000), _));
  expectIdleCheckTimer(server_.dispatcher_);
  listener_foo_update1->target_.ready();
  checkStats(__LINE__, 1, 1, 0, 0, 1, 0, 1);
  EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
  filter_chain_drain_timer->invokeCallback();

  // Stop the active listener listener_foo_update1.
  std::function<void()> stop_completion;
  EXPECT_CALL(*worker_, stopListener(_, _, _))
      .WillOnce([&stop_completion](Network::ListenerConfig&,
                                   const Network::ExtraShutdownListenerOptions&,
                                   std::function<void()> completion) -> void {
        ASSERT_TRUE(completion != nullptr);
        stop_completion = std::move(completion);
      });
  EXPECT_CALL(*listener_foo_update1->drain_manager_,
              startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(manager_->removeListener("foo"));

  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo_update1->drain_manager_->drain_sequence_completion_();

  EXPECT_CALL(*listener_foo_update1, onDestroy());
  worker_->callRemovalCompletion();

  // The snapshot of the listener manager is
  // 1) listener_foo is draining filter chain. The listen socket is open.
  // 2) No listen is active. Note that listener_foo_update1 is stopped.
  //
  // The next step is to add a listener on the same socket address and the listen socket of
  // listener_foo will be duplicated.
  auto listener_foo_expect_reuse_socket = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, _, _, _)).Times(0);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(listener_foo_expect_reuse_socket->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml), "version1", true));

  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_CALL(*listener_foo_expect_reuse_socket, onDestroy());
}

TEST_P(ListenerManagerImplTest,
       ListenSocketFactoryIsClonedFromListenerDrainingFilterChainWithMultipleAddresses) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  // Add foo listener.
  const std::string listener_foo_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.2
      port_value: 4567
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0)).Times(2);
  EXPECT_CALL(listener_foo->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml)));
  checkStats(__LINE__, 1, 0, 0, 1, 0, 0, 0);
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(1UL, manager_->listeners().size());

  // Update foo into warming.
  const std::string listener_foo_update1_yaml = R"EOF(
name: foo
traffic_direction: INBOUND
address:
  socket_address:
      address: 127.0.0.1
      port_value: 1234
additional_addresses:
- address:
    socket_address:
      address: 127.0.0.2
      port_value: 4567
filter_chains:
- filters:
  filter_chain_match:
    destination_port: 1234
  )EOF";

  ListenerHandle* listener_foo_update1 = expectListenerOverridden(true, listener_foo);
  EXPECT_CALL(*listener_factory_.socket_, duplicate()).Times(2);
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml)));
  EXPECT_EQ(1UL, manager_->listeners().size());
  EXPECT_EQ(1, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());
  checkStats(__LINE__, 1, 1, 0, 1, 1, 0, 0);

  // The warmed up starts the drain timer.
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  ON_CALL(server_.options_, drainTime()).WillByDefault(Return(std::chrono::seconds(600)));
  Event::MockTimer* filter_chain_drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*filter_chain_drain_timer, enableTimer(std::chrono::milliseconds(600000), _));
  expectIdleCheckTimer(server_.dispatcher_);
  listener_foo_update1->target_.ready();
  checkStats(__LINE__, 1, 1, 0, 0, 1, 0, 1);
  EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
  filter_chain_drain_timer->invokeCallback();

  // Stop the active listener listener_foo_update1.
  std::function<void()> stop_completion;
  EXPECT_CALL(*worker_, stopListener(_, _, _))
      .WillOnce([&stop_completion](Network::ListenerConfig&,
                                   const Network::ExtraShutdownListenerOptions&,
                                   std::function<void()> completion) -> void {
        ASSERT_TRUE(completion != nullptr);
        stop_completion = std::move(completion);
      });
  EXPECT_CALL(*listener_foo_update1->drain_manager_,
              startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(manager_->removeListener("foo"));

  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo_update1->drain_manager_->drain_sequence_completion_();

  EXPECT_CALL(*listener_foo_update1, onDestroy());
  worker_->callRemovalCompletion();

  // The snapshot of the listener manager is
  // 1) listener_foo is draining filter chain. The listen socket is open.
  // 2) No listen is active. Note that listener_foo_update1 is stopped.
  //
  // The next step is to add a listener on the same socket address and the listen socket of
  // listener_foo will be duplicated.
  auto listener_foo_expect_reuse_socket = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, _, _, _)).Times(0);
  EXPECT_CALL(*listener_factory_.socket_, duplicate()).Times(2);
  EXPECT_CALL(listener_foo_expect_reuse_socket->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml), "version1", true));

  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_CALL(*listener_foo_expect_reuse_socket, onDestroy());
}

TEST(ListenerMessageUtilTest, ListenerMessageSameAreEquivalent) {
  envoy::config::listener::v3::Listener listener1;
  envoy::config::listener::v3::Listener listener2;
  EXPECT_TRUE(Server::ListenerMessageUtil::filterChainOnlyChange(listener1, listener2));
}

TEST(ListenerMessageUtilTest, ListenerMessageHaveDifferentNameNotEquivalent) {
  envoy::config::listener::v3::Listener listener1;
  listener1.set_name("listener1");
  envoy::config::listener::v3::Listener listener2;
  listener2.set_name("listener2");
  EXPECT_FALSE(Server::ListenerMessageUtil::filterChainOnlyChange(listener1, listener2));
}

TEST(ListenerMessageUtilTest, ListenerDefaultFilterChainChangeIsAlwaysFilterChainOnlyChange) {
  envoy::config::listener::v3::Listener listener1;
  listener1.set_name("common");
  envoy::config::listener::v3::FilterChain default_filter_chain_1;
  default_filter_chain_1.set_name("127.0.0.1");
  envoy::config::listener::v3::Listener listener2;
  listener2.set_name("common");
  envoy::config::listener::v3::FilterChain default_filter_chain_2;
  default_filter_chain_2.set_name("127.0.0.2");

  {
    listener1.clear_default_filter_chain();
    listener2.clear_default_filter_chain();
    EXPECT_TRUE(Server::ListenerMessageUtil::filterChainOnlyChange(listener1, listener2));
  }
  {
    *listener1.mutable_default_filter_chain() = default_filter_chain_1;
    listener2.clear_default_filter_chain();
    EXPECT_TRUE(Server::ListenerMessageUtil::filterChainOnlyChange(listener1, listener2));
  }
  {
    listener1.clear_default_filter_chain();
    *listener2.mutable_default_filter_chain() = default_filter_chain_2;
    EXPECT_TRUE(Server::ListenerMessageUtil::filterChainOnlyChange(listener1, listener2));
  }
  {
    *listener1.mutable_default_filter_chain() = default_filter_chain_1;
    *listener2.mutable_default_filter_chain() = default_filter_chain_2;
    EXPECT_TRUE(Server::ListenerMessageUtil::filterChainOnlyChange(listener1, listener2));
  }
  {
    listener1.clear_default_filter_chain();
    listener2.clear_default_filter_chain();
    const std::string filter_chain_matcher = R"EOF(
       matcher_tree:
         input:
           name: port
           typed_config:
             "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DestinationPortInput
         exact_match_map:
           map:
             "10000":
               action:
                 name: foo
                 typed_config:
                   "@type": type.googleapis.com/google.protobuf.StringValue
                   value: foo
    )EOF";
    TestUtility::loadFromYaml(filter_chain_matcher, *listener2.mutable_filter_chain_matcher());
    EXPECT_TRUE(Server::ListenerMessageUtil::filterChainOnlyChange(listener1, listener2));
  }
}

TEST(ListenerMessageUtilTest,
     ListenerMessageHaveDifferentAddressesAreFilterChainAndAddressOnlyChange) {
  envoy::config::listener::v3::Listener listener1;
  listener1.set_name("common");
  listener1.mutable_address()->mutable_socket_address()->set_address("127.0.0.1");
  envoy::config::listener::v3::Listener listener2;
  listener2.set_name("common");
  listener2.mutable_address()->mutable_socket_address()->set_address("127.0.0.2");
  listener2.add_additional_addresses()->mutable_address()->mutable_socket_address()->set_address(
      "127.0.0.3");
  listener2.add_filter_chains()->set_name("foo");
  EXPECT_FALSE(Server::ListenerMessageUtil::filterChainOnlyChange(listener1, listener2));
  EXPECT_TRUE(Server::ListenerMessageUtil::filterChainAndAddressOnlyChange(listener1, listener2));
  EXPECT_FALSE(Server::ListenerMessageUtil::addressesEqual(listener1, listener2));

  listener2.set_stat_prefix("foo");
  EXPECT_FALSE(Server::ListenerMessageUtil::filterChainAndAddressOnlyChange(listener1, listener2));
}

TEST(ListenerMessageUtilTest, FilterChainAndAddressOnlyChangeComparesOtherFieldsExactly) {
  envoy::config::listener::v3::Listener listener1;
  listener1.set_name("common");
  envoy::config::listener::v3::Listener listener2 = listener1;
  listener2.mutable_tcp_keepalive();
  EXPECT_TRUE(Server::ListenerMessageUtil::filterChainOnlyChange(listener1, listener2));
  EXPECT_FALSE(Server::ListenerMessageUtil::filterChainAndAddressOnlyChange(listener1, listener2));
}

TEST(ListenerMessageUtilTest, ListenerMessageHaveReorderedAdditionalAddressesAreAddressesEqual) {
  envoy::config::listener::v3::Listener listener1;
  listener1.add_additional_addresses()->mutable_address()->mutable_socket_address()->set_address(
      "127.0.0.2");
  listener1.add_additional_addresses()->mutable_address()->mutable_socket_address()->set_address(
      "127.0.0.3");
  envoy::config::listener::v3::Listener listener2;
  listener2.add_additional_addresses()->mutable_address()->mutable_socket_address()->set_address(
      "127.0.0.3");
  listener2.add_additional_addresses()->mutable_address()->mutable_socket_address()->set_address(
      "127.0.0.2");
  listener2.set_stat_prefix("foo");
  EXPECT_TRUE(Server::ListenerMessageUtil::addressesEqual(listener1, listener2));
}

TEST(ListenerMessageUtilTest, ListenerMessageHaveDifferentFilterChainsAreEquivalent) {
  envoy::config::listener::v3::Listener listener1;
  listener1.set_name("common");
  auto add_filter_chain_1 = listener1.add_filter_chains();
  add_filter_chain_1->set_name("127.0.0.1");

  envoy::config::listener::v3::Listener listener2;
  listener2.set_name("common");
  auto add_filter_chain_2 = listener2.add_filter_chains();
  add_filter_chain_2->set_name("127.0.0.2");

  EXPECT_TRUE(Server::ListenerMessageUtil::filterChainOnlyChange(listener1, listener2));
}

TEST_P(ListenerManagerImplForInPlaceFilterChainUpdateTest, InvalidAddress) {
  // Worker is not started yet.
  envoy::config::listener::v3::Listener listener_proto;
  std::ignore = Protobuf::TextFormat::ParseFromString(R"EOF(
    name: "foo"
    address: {
      socket_address: {
        address: "127.0.0.1.0"
        port_value: 1234
      }
    }
    filter_chains: {}
  )EOF",
                                                      &listener_proto);
  EXPECT_EQ(manager_->addOrUpdateListener(listener_proto, "", true).status().message(),
            "malformed IP address: 127.0.0.1.0");
}

TEST_P(ListenerManagerImplForInPlaceFilterChainUpdateTest, TraditionalUpdateIfWorkerNotStarted) {
  // Worker is not started yet.
  auto listener_proto = createDefaultListener();
  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(listener_proto);
  EXPECT_EQ(1u, manager_->listeners().size());

  // Mutate the listener message as filter chain change only.
  auto new_listener_proto = listener_proto;
  new_listener_proto.mutable_filter_chains(0)
      ->mutable_filter_chain_match()
      ->mutable_destination_port()
      ->set_value(9999);

  EXPECT_CALL(*listener_foo, onDestroy());
  ListenerHandle* listener_foo_update1 = expectListenerCreate(false, true);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  addOrUpdateListener(new_listener_proto);
  EXPECT_CALL(*listener_foo_update1, onDestroy());
  EXPECT_EQ(0, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());
}

// This case verifies that listeners that share port but do not share socket type (TCP vs. UDP)
// do not share a listener.
TEST_P(ListenerManagerImplForInPlaceFilterChainUpdateTest, TraditionalUpdateIfDifferentSocketType) {
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  auto listener_proto = createDefaultListener();

  ListenerHandle* listener_foo = expectListenerCreate(false, true);

  expectAddListener(listener_proto, listener_foo);

  auto new_listener_proto = listener_proto;
  new_listener_proto.mutable_address()->mutable_socket_address()->set_protocol(
      envoy::config::core::v3::SocketAddress_Protocol::SocketAddress_Protocol_UDP);
  EXPECT_CALL(server_.validation_context_, staticValidationVisitor()).Times(0);
  EXPECT_CALL(server_.validation_context_, dynamicValidationVisitor());
  EXPECT_CALL(listener_factory_, createDrainManager_(_));
  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(new_listener_proto), EnvoyException,
                            "error adding listener '127.0.0.1:1234': 1 filter chain(s) specified "
                            "for connection-less UDP listener.");

  expectRemove(new_listener_proto, listener_foo, *listener_factory_.socket_);
  EXPECT_EQ(0UL, manager_->listeners().size());
  EXPECT_EQ(0, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());
}

TEST_P(ListenerManagerImplForInPlaceFilterChainUpdateTest,
       DEPRECATED_FEATURE_TEST(TraditionalUpdateIfImplicitProxyProtocolChanges)) {
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  auto listener_proto = createDefaultListener();

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  expectAddListener(listener_proto, listener_foo);

  ListenerHandle* listener_foo_update1 = expectListenerCreate(false, true);

  auto new_listener_proto = listener_proto;
  new_listener_proto.mutable_filter_chains(0)->mutable_use_proxy_proto()->set_value(true);

  auto duplicated_socket =
      expectUpdateToThenDrain(new_listener_proto, listener_foo, *listener_factory_.socket_);
  expectRemove(new_listener_proto, listener_foo_update1, *duplicated_socket);
  EXPECT_EQ(0UL, manager_->listeners().size());
  EXPECT_EQ(0, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());
}

TEST_P(ListenerManagerImplForInPlaceFilterChainUpdateTest, TraditionalUpdateOnZeroFilterChain) {
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  auto listener_proto = createDefaultListener();

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  expectAddListener(listener_proto, listener_foo);

  auto new_listener_proto = listener_proto;
  new_listener_proto.clear_filter_chains();
  EXPECT_CALL(server_.validation_context_, staticValidationVisitor()).Times(0);
  EXPECT_CALL(server_.validation_context_, dynamicValidationVisitor());
  EXPECT_CALL(listener_factory_, createDrainManager_(_));
  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(new_listener_proto), EnvoyException,
                            "error adding listener '127.0.0.1:1234': no filter chains specified");

  expectRemove(listener_proto, listener_foo, *listener_factory_.socket_);
  EXPECT_EQ(0UL, manager_->listeners().size());
  EXPECT_EQ(0, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());
}

TEST_P(ListenerManagerImplForInPlaceFilterChainUpdateTest,
       TraditionalUpdateIfListenerConfigHasUpdateOtherThanFilterChain) {
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  auto listener_proto = createDefaultListener();

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  expectAddListener(listener_proto, listener_foo);

  ListenerHandle* listener_foo_update1 = expectListenerCreate(false, true);

  auto new_listener_proto = listener_proto;
  new_listener_proto.set_traffic_direction(::envoy::config::core::v3::TrafficDirection::INBOUND);
  auto duplicated_socket =
      expectUpdateToThenDrain(new_listener_proto, listener_foo, *listener_factory_.socket_);

  expectRemove(new_listener_proto, listener_foo_update1, *duplicated_socket);

  EXPECT_EQ(0UL, manager_->listeners().size());
  EXPECT_EQ(0, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());
}

class ListenerManagerImplInPlaceAddressUpdateTest
    : public ListenerManagerImplForInPlaceFilterChainUpdateTest {
public:
  using InPlaceUpdate = ListenerImpl::InPlaceUpdate;

  void SetUp() override {
    ListenerManagerImplForInPlaceFilterChainUpdateTest::SetUp();
#ifdef WIN32
    GTEST_SKIP() << "Envoy always uses ExactBalance at WIN32.";
#endif
  }

  void startWorkers() {
    EXPECT_CALL(*worker_, start(_, _, _));
    ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
  }

  // A listener named foo that listens on port 1234 of the given IPs.
  envoy::config::listener::v3::Listener listenerProto(const std::vector<std::string>& ips) {
    envoy::config::listener::v3::Listener listener_proto = parseListenerFromV3Yaml(R"EOF(
name: foo
filter_chains:
- filters: []
  name: foo
)EOF");
    for (uint32_t i = 0; i < ips.size(); i++) {
      auto* socket_address = i == 0 ? listener_proto.mutable_address()->mutable_socket_address()
                                    : listener_proto.add_additional_addresses()
                                          ->mutable_address()
                                          ->mutable_socket_address();
      socket_address->set_address(ips[i]);
      socket_address->set_port_value(1234);
    }
    return listener_proto;
  }

  std::shared_ptr<NiceMock<Network::MockListenSocket>>
  expectListenSocket(const std::string& address,
                     ListenerComponentFactory::BindType bind_type = default_bind_type) {
    auto socket = std::make_shared<NiceMock<Network::MockListenSocket>>();
    EXPECT_CALL(
        listener_factory_,
        createListenSocket(Pointee(Property(&Network::Address::Instance::asString, address)), _, _,
                           bind_type, _, 0))
        .WillOnce(Return(socket));
    return socket;
  }

  // Adds an active listener that builds 1 + further_filter_chain_builds filter chains. gMock tries
  // the newest expectation first, so the listener handle takes the last build.
  ListenerHandle* addActiveListener(const envoy::config::listener::v3::Listener& listener_proto,
                                    uint32_t further_filter_chain_builds = 0) {
    ListenerHandle* listener_handle = expectListenerCreate(false, true);
    for (uint32_t i = 0; i < further_filter_chain_builds; i++) {
      expectFilterChainBuild();
    }
    EXPECT_CALL(*worker_, addListener(Eq(std::nullopt), _, _, _, _));
    EXPECT_TRUE(addOrUpdateListener(listener_proto));
    worker_->callAddCompletion();
    return listener_handle;
  }

  // A full update that flips the ipv4_compat of `::` replaces a warming address update. Only with
  // reuse port does it open a new socket rather than clone the socket of the active listener.
  void fullUpdateWithIpv4CompatChangeReplacesWarmingAddressUpdate(bool reuse_port) {
    const ListenerComponentFactory::BindType bind_type =
        reuse_port ? ListenerComponentFactory::BindType::ReusePort
                   : ListenerComponentFactory::BindType::NoReusePort;
    startWorkers();
    auto listener_proto = listenerProto({"::"});
    listener_proto.mutable_enable_reuse_port()->set_value(reuse_port);
    auto socket1 = expectListenSocket("[::]:1234", bind_type);
    setSocketModes(*socket1, /*v6only=*/true, reuse_port);
    ListenerHandle* listener_foo = addActiveListener(listener_proto);

    // An address update that waits for the initialization of its added filter chain.
    auto warming_listener_proto = listenerProto({"::", "127.0.0.2"});
    warming_listener_proto.mutable_enable_reuse_port()->set_value(reuse_port);
    auto* filter_chain = warming_listener_proto.add_filter_chains();
    filter_chain->set_name("bar");
    filter_chain->mutable_filter_chain_match()->mutable_destination_port()->set_value(1234);
    ListenerHandle* listener_foo_update1 = expectListenerOverridden(true, listener_foo);
    expectListenSocket("127.0.0.2:1234", bind_type);
    EXPECT_CALL(listener_foo_update1->target_, initialize());
    EXPECT_TRUE(addOrUpdateListener(warming_listener_proto));

    auto new_listener_proto = listener_proto;
    new_listener_proto.mutable_address()->mutable_socket_address()->set_ipv4_compat(true);
    ListenerHandle* listener_foo_update2 = expectListenerCreate(false, true);
    if (reuse_port) {
      EXPECT_CALL(*socket1, duplicate()).Times(0);
      expectListenSocket("[::]:1234", bind_type);
    } else {
      EXPECT_CALL(*socket1, duplicate());
    }
    EXPECT_CALL(*listener_foo_update1, onDestroy());
    EXPECT_CALL(*worker_, addListener(Eq(std::nullopt), _, _, _, _));
    EXPECT_CALL(*worker_, stopListener(_, _, _));
    EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
    const std::string warning = "listener 'foo' keeps the socket for address [::]:1234, whose "
                                "IPV6_V6ONLY mode differs from the ipv4_compat of the listener";
    if (reuse_port) {
      EXPECT_TRUE(addOrUpdateListener(new_listener_proto));
    } else {
      EXPECT_LOG_CONTAINS("warn", warning, EXPECT_TRUE(addOrUpdateListener(new_listener_proto)));
    }
    checkStats(__LINE__, 1, 2, 0, 0, 1, 1, 0);

    EXPECT_CALL(*listener_foo, onDestroy());
    EXPECT_CALL(*listener_foo_update2, onDestroy());
  }

  // The listener handle expects one filter chain build, so each further build loads its filters.
  void expectFilterChainBuild() {
    EXPECT_CALL(listener_factory_, createNetworkFilterFactoryList(_, _))
        .WillOnce(testing::DoDefault())
        .RetiresOnSaturation();
  }

  // Applies the update in place and returns the drain timer of the replaced listener.
  Event::MockTimer* updateInPlace(const envoy::config::listener::v3::Listener& listener_proto) {
    EXPECT_CALL(server_.validation_context_, dynamicValidationVisitor());
    EXPECT_CALL(*worker_, addListener(Optional(_), _, _, _, _));
    auto* drain_timer = new Event::MockTimer(&server_.dispatcher_);
    EXPECT_CALL(*drain_timer, enableTimer(_, _));
    EXPECT_TRUE(addOrUpdateListener(listener_proto));
    worker_->callAddCompletion();
    return drain_timer;
  }

  Network::ListenSocketFactory& socketFactory(uint32_t index) {
    return *manager_->listeners().front().get().listenSocketFactories()[index];
  }

  ListenerImpl& activeListener() {
    return dynamic_cast<ListenerImpl&>(manager_->listeners().front().get());
  }

  uint64_t addressesDraining() {
    return server_.stats_store_
        .gauge("listener_manager.total_listener_addresses_draining",
               Stats::Gauge::ImportMode::NeverImport)
        .value();
  }

  // A standalone listener whose socket factories are bound to the given addresses.
  std::unique_ptr<ListenerImpl>
  listenerWithBoundAddresses(const envoy::config::listener::v3::Listener& listener_proto,
                             const std::vector<std::string>& bound_addresses) {
    auto listener = *ListenerImpl::create(listener_proto, "", *manager_, "foo", true, false, 0, 0);
    for (const std::string& bound_address : bound_addresses) {
      auto socket_factory = std::make_unique<NiceMock<Network::MockListenSocketFactory>>();
      ON_CALL(*socket_factory, localAddress())
          .WillByDefault(ReturnRefOfCopy(*Network::Utility::resolveUrl("tcp://" + bound_address)));
      EXPECT_OK(listener->addSocketFactory(std::move(socket_factory)));
    }
    return listener;
  }
};

TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, AddAddress) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1"}));

  // Only the added address gets a socket, which starts listening when the update is applied.
  auto socket2 = expectListenSocket("127.0.0.2:1234");
  EXPECT_CALL(*socket1->io_handle_, listen(_)).Times(0);
  EXPECT_CALL(*socket2->io_handle_, listen(_));
  Event::MockTimer* drain_timer = updateInPlace(listenerProto({"127.0.0.1", "127.0.0.2"}));
  EXPECT_EQ(1, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());
  checkStats(__LINE__, 1, 1, 0, 0, 1, 0, 0);

  // The kept address shares the socket of the replaced listener.
  ASSERT_EQ(2, manager_->listeners().front().get().listenSocketFactories().size());
  EXPECT_EQ(socket1, socketFactory(0).getListenSocket(0));
  EXPECT_EQ(socket2, socketFactory(1).getListenSocket(0));

  // The drain of the replaced listener only removes its filter chains.
  EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
  drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_TRUE(socket1->isOpen());
  EXPECT_FALSE(server_.stats_store_
                   .gauge("listener_manager.total_listener_addresses_draining",
                          Stats::Gauge::ImportMode::NeverImport)
                   .used());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// Without reuse_port, the kept addresses share their sockets instead of binding them again.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, AddAddressWithoutReusePort) {
  startWorkers();
  auto listener_proto = listenerProto({"127.0.0.1"});
  listener_proto.mutable_enable_reuse_port()->set_value(false);
  auto socket1 =
      expectListenSocket("127.0.0.1:1234", ListenerComponentFactory::BindType::NoReusePort);
  ListenerHandle* listener_foo = addActiveListener(listener_proto);

  auto new_listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  new_listener_proto.mutable_enable_reuse_port()->set_value(false);
  auto socket2 =
      expectListenSocket("127.0.0.2:1234", ListenerComponentFactory::BindType::NoReusePort);
  Event::MockTimer* drain_timer = updateInPlace(new_listener_proto);
  EXPECT_EQ(socket1, socketFactory(0).getListenSocket(0));
  EXPECT_EQ(socket2, socketFactory(1).getListenSocket(0));

  EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
  drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();

  EXPECT_CALL(*listener_foo, onDestroy());
}

// An in place update drains the default filter chain only when it rebuilds or removes it.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, DrainDefaultFilterChainOnlyWhenNotReused) {
  startWorkers();
  auto listener_proto = listenerProto({"127.0.0.1"});
  listener_proto.mutable_default_filter_chain()->set_name("default");
  // A message comparison never finds a default filter chain holding a NaN equal to itself, so a
  // drain that compared messages would drain the default filter chain this update reuses.
  Config::Metadata::mutableMetadataValue(
      *listener_proto.mutable_default_filter_chain()->mutable_metadata(), "test", "nan")
      .set_number_value(std::numeric_limits<double>::quiet_NaN());
  auto socket = expectListenSocket("127.0.0.1:1234");
  ListenerHandle* listener_foo = addActiveListener(listener_proto, 1);

  listener_proto.mutable_filter_chains(0)->set_name("bar");
  expectFilterChainBuild();
  EXPECT_CALL(
      *worker_,
      onFilterChainDrain(_, ElementsAre(Pointee(Property(&Network::FilterChain::name, "foo"))), _));
  updateInPlace(listener_proto);

  listener_proto.mutable_default_filter_chain()->set_name("new_default");
  expectFilterChainBuild();
  EXPECT_CALL(*worker_,
              onFilterChainDrain(
                  _, ElementsAre(Pointee(Property(&Network::FilterChain::name, "default"))), _));
  updateInPlace(listener_proto);

  listener_proto.clear_default_filter_chain();
  EXPECT_CALL(
      *worker_,
      onFilterChainDrain(
          _, ElementsAre(Pointee(Property(&Network::FilterChain::name, "new_default"))), _));
  updateInPlace(listener_proto);

  EXPECT_CALL(*listener_foo, onDestroy());
}

// An in place update keeps a default filter chain whose Any payload arrives serialized in another
// order.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, KeepDefaultFilterChainWithReserializedAny) {
  startWorkers();
  auto listener_proto = listenerProto({"127.0.0.1"});
  listener_proto.mutable_default_filter_chain()->set_name("default");
  auto& typed_metadata = (*listener_proto.mutable_default_filter_chain()
                               ->mutable_metadata()
                               ->mutable_typed_filter_metadata())["test"];
  typed_metadata.set_type_url("type.googleapis.com/google.protobuf.Struct");
  // The same struct with its two fields serialized in two orders.
  typed_metadata.set_value(Base64::decode("CgsKA2NkZRIEGgJpagoLCgJhYhIFGgNmZ2g="));
  auto socket = expectListenSocket("127.0.0.1:1234");
  ListenerHandle* listener_foo = addActiveListener(listener_proto, 1);

  auto reserialized_listener_proto = listener_proto;
  reserialized_listener_proto.mutable_filter_chains(0)->set_name("bar");
  (*reserialized_listener_proto.mutable_default_filter_chain()
        ->mutable_metadata()
        ->mutable_typed_filter_metadata())["test"]
      .set_value(Base64::decode("CgsKAmFiEgUaA2ZnaAoLCgNjZGUSBBoCaWo="));
  ASSERT_NE(
      MessageUtil::serializeDeterministically(listener_proto.default_filter_chain()),
      MessageUtil::serializeDeterministically(reserialized_listener_proto.default_filter_chain()));
  ASSERT_TRUE(Protobuf::util::MessageDifferencer::Equals(
      listener_proto.default_filter_chain(), reserialized_listener_proto.default_filter_chain()));
  expectFilterChainBuild();
  EXPECT_CALL(
      *worker_,
      onFilterChainDrain(_, ElementsAre(Pointee(Property(&Network::FilterChain::name, "foo"))), _));
  updateInPlace(reserialized_listener_proto);

  EXPECT_CALL(*listener_foo, onDestroy());
}

// Linux is the only platform allowing the enable_reuse_port as true.
#ifdef __linux__
// With the runtime guard disabled, an address update drains the entire listener.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, AddAddressWithGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.listener_in_place_address_update", "false"}});
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1"}));

  ListenerHandle* listener_foo_update1 = expectListenerCreate(false, true);
  expectListenSocket("127.0.0.1:1234");
  expectListenSocket("127.0.0.2:1234");
  EXPECT_CALL(*worker_, addListener(Eq(std::nullopt), _, _, _, _));
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(addOrUpdateListener(listenerProto({"127.0.0.1", "127.0.0.2"})));
  EXPECT_EQ(0, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());
  checkStats(__LINE__, 1, 1, 0, 0, 1, 1, 0);

  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_CALL(*listener_foo_update1, onDestroy());
}
#endif

TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, RemoveAddress) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  auto socket2 = expectListenSocket("127.0.0.2:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1", "127.0.0.2"}));
  const Network::ListenerConfig& replaced_listener = manager_->listeners().front().get();

  // The workers stop accepting connections on the removed address before the update is applied, and
  // its connections start draining with the same drain event as the filter chains.
  Sequence sequence;
  std::function<void()> stop_completion;
  Network::ConnectionDrainEvent filter_chain_drain_event;
  Network::ConnectionDrainEvent addresses_drain_event;
  EXPECT_CALL(*worker_,
              stopListenerAddresses(Ref(replaced_listener),
                                    ElementsAre(Pointee(Property(
                                        &Network::Address::Instance::asString, "127.0.0.2:1234"))),
                                    _))
      .InSequence(sequence)
      .WillOnce(SaveArg<2>(&stop_completion));
  EXPECT_CALL(*worker_, addListener(Optional(_), _, _, _, _)).InSequence(sequence);
  EXPECT_CALL(*worker_, onFilterChainDrain(_, IsEmpty(), _))
      .InSequence(sequence)
      .WillOnce(SaveArg<2>(&filter_chain_drain_event));
  EXPECT_CALL(*worker_, onListenerAddressesDrain(Ref(replaced_listener), _))
      .InSequence(sequence)
      .WillOnce(SaveArg<1>(&addresses_drain_event));
  EXPECT_CALL(server_.validation_context_, dynamicValidationVisitor());
  auto* drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*drain_timer, enableTimer(_, _));
  EXPECT_TRUE(addOrUpdateListener(listenerProto({"127.0.0.1"}), "version2"));
  EXPECT_EQ(filter_chain_drain_event.start_time, addresses_drain_event.start_time);
  EXPECT_EQ(filter_chain_drain_event.strategy, addresses_drain_event.strategy);
  EXPECT_EQ(1, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());
  EXPECT_EQ("version2",
            dynamic_cast<ListenerImpl&>(manager_->listeners().front().get()).versionInfo());
  checkStats(__LINE__, 1, 1, 0, 0, 1, 0, 0);
  EXPECT_EQ(1, addressesDraining());
  ASSERT_EQ(1, manager_->listeners().front().get().listenSocketFactories().size());
  EXPECT_EQ(socket1, socketFactory(0).getListenSocket(0));

  // The socket of the removed address closes once all workers have stopped accepting connections on
  // it.
  worker_->callAddCompletion();
  EXPECT_TRUE(socket2->isOpen());
  stop_completion();
  EXPECT_FALSE(socket2->isOpen());
  EXPECT_TRUE(socket1->isOpen());

  // The drain of the replaced listener removes its stopped addresses on the workers.
  EXPECT_CALL(*worker_, removeListenerAddresses(Ref(replaced_listener))).InSequence(sequence);
  EXPECT_CALL(*worker_, removeFilterChains(_, _, _)).InSequence(sequence);
  drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_EQ(0, addressesDraining());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// An address that is removed and added again gets a new socket and a new connection balancer,
// while the kept address keeps its connection balancer.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, AddBackRemovedAddress) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  auto socket2 = expectListenSocket("127.0.0.2:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1", "127.0.0.2"}));
  Network::ListenerConfig& listener = manager_->listeners().front().get();
  const Network::Address::Instance& address1 = *listener.listenSocketFactories()[0]->localAddress();
  const Network::Address::Instance& address2 = *listener.listenSocketFactories()[1]->localAddress();

  EXPECT_CALL(*worker_, stopListenerAddresses(_, _, _));
  updateInPlace(listenerProto({"127.0.0.1"}));
  auto new_socket2 = expectListenSocket("127.0.0.2:1234");
  updateInPlace(listenerProto({"127.0.0.1", "127.0.0.2"}));
  Network::ListenerConfig& new_listener = manager_->listeners().front().get();
  EXPECT_EQ(socket1, socketFactory(0).getListenSocket(0));
  EXPECT_EQ(new_socket2, socketFactory(1).getListenSocket(0));
  EXPECT_EQ(&listener.connectionBalancer(address1), &new_listener.connectionBalancer(address1));
  EXPECT_NE(&listener.connectionBalancer(address2), &new_listener.connectionBalancer(address2));

  EXPECT_CALL(*listener_foo, onDestroy());
}

// An address that is added back before the sockets of its removal close keeps listening on them.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, AddBackAddressBeforeItsSocketsClose) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  auto socket2 = expectListenSocket("127.0.0.2:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1", "127.0.0.2"}));
  std::function<void()> stop_completion;
  EXPECT_CALL(*worker_, stopListenerAddresses(_, _, _)).WillOnce(SaveArg<2>(&stop_completion));
  updateInPlace(listenerProto({"127.0.0.1"}));

  EXPECT_CALL(*socket2, duplicate());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, _, _, _)).Times(0);
  updateInPlace(listenerProto({"127.0.0.1", "127.0.0.2"}));
  const Network::SocketSharedPtr cloned_socket2 = socketFactory(1).getListenSocket(0);
  EXPECT_NE(socket2, cloned_socket2);

  stop_completion();
  EXPECT_FALSE(socket2->isOpen());
  EXPECT_TRUE(cloned_socket2->isOpen());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// An address that is added back with a new configuration gets new sockets, even before the sockets
// of its removal close.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, AddBackChangedAddressBeforeItsSocketsClose) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  auto socket2 = expectListenSocket("127.0.0.2:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1", "127.0.0.2"}));
  std::function<void()> stop_completion;
  EXPECT_CALL(*worker_, stopListenerAddresses(_, _, _)).WillOnce(SaveArg<2>(&stop_completion));
  updateInPlace(listenerProto({"127.0.0.1"}));

  auto new_listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  new_listener_proto.mutable_additional_addresses(0)
      ->mutable_tcp_keepalive()
      ->mutable_keepalive_probes()
      ->set_value(3);
  EXPECT_CALL(*socket2, duplicate()).Times(0);
  auto new_socket2 = expectListenSocket("127.0.0.2:1234");
  updateInPlace(new_listener_proto);
  EXPECT_EQ(new_socket2, socketFactory(1).getListenSocket(0));
  EXPECT_TRUE(socket2->isOpen());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// Linux is the only platform allowing the enable_reuse_port as true.
#ifdef __linux__
// A filter chain only update that changes the socket options of the listener gets sockets with the
// old socket options, so an address update after it drains the entire listener, and so does one
// after a full update that clones these sockets.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, AddressUpdateAfterSocketOptionsChange) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1"}));
  auto new_listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  EXPECT_EQ(InPlaceUpdate::FilterChainsAndAddresses,
            activeListener().supportUpdateFilterChain(new_listener_proto, true));

  auto listener_proto = listenerProto({"127.0.0.1"});
  listener_proto.mutable_tcp_keepalive();
  EXPECT_EQ(InPlaceUpdate::FilterChains,
            activeListener().supportUpdateFilterChain(listener_proto, true));
  auto socket1_update1 = expectListenSocket("127.0.0.1:1234");
  updateInPlace(listener_proto);
  new_listener_proto.mutable_tcp_keepalive();
  EXPECT_EQ(InPlaceUpdate::None,
            activeListener().supportUpdateFilterChain(new_listener_proto, true));

  listener_proto.mutable_per_connection_buffer_limit_bytes()->set_value(1024);
  ListenerHandle* listener_foo_update2 = expectListenerCreate(false, true);
  EXPECT_CALL(*socket1_update1, duplicate());
  EXPECT_CALL(*worker_, addListener(Eq(std::nullopt), _, _, _, _));
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(addOrUpdateListener(listener_proto));
  new_listener_proto.mutable_per_connection_buffer_limit_bytes()->set_value(1024);
  EXPECT_EQ(InPlaceUpdate::None,
            activeListener().supportUpdateFilterChain(new_listener_proto, true));

  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_CALL(*listener_foo_update2, onDestroy());
}
#endif

// A filter chain only update that drops `bind_to_port` set to false keeps the unbound sockets and
// the worker listeners, so an address update after it drains the entire listener.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, AddressUpdateAfterBindToPortChange) {
  startWorkers();
  auto listener_proto = listenerProto({"127.0.0.1"});
  listener_proto.mutable_bind_to_port()->set_value(false);
  auto socket1 = expectListenSocket("127.0.0.1:1234", ListenerComponentFactory::BindType::NoBind);
  ListenerHandle* listener_foo = addActiveListener(listener_proto);

  listener_proto.clear_bind_to_port();
  EXPECT_EQ(InPlaceUpdate::FilterChains,
            activeListener().supportUpdateFilterChain(listener_proto, true));
  EXPECT_CALL(*socket1, duplicate());
  updateInPlace(listener_proto);
  EXPECT_EQ(InPlaceUpdate::None, activeListener().supportUpdateFilterChain(
                                     listenerProto({"127.0.0.1", "127.0.0.2"}), true));

  EXPECT_CALL(*listener_foo, onDestroy());
}

// An address that another listener removes gets new sockets, even before the sockets of its
// removal close, and removing it again leaves the sockets of the other listener open.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, AddAddressRemovedByOtherListener) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1"}));
  auto bar_listener_proto = listenerProto({"127.0.0.2", "127.0.0.3"});
  bar_listener_proto.set_name("bar");
  auto socket2 = expectListenSocket("127.0.0.2:1234");
  auto socket3 = expectListenSocket("127.0.0.3:1234");
  ListenerHandle* listener_bar = addActiveListener(bar_listener_proto);
  std::function<void()> bar_stop_completion;
  EXPECT_CALL(*worker_, stopListenerAddresses(_, _, _)).WillOnce(SaveArg<2>(&bar_stop_completion));
  bar_listener_proto.mutable_additional_addresses()->Clear();
  updateInPlace(bar_listener_proto);

  EXPECT_CALL(*socket3, duplicate()).Times(0);
  auto new_socket3 = expectListenSocket("127.0.0.3:1234");
  updateInPlace(listenerProto({"127.0.0.1", "127.0.0.3"}));
  EXPECT_EQ(new_socket3, socketFactory(1).getListenSocket(0));
  EXPECT_TRUE(socket3->isOpen());

  EXPECT_CALL(*worker_, stopListenerAddresses(_, _, _));
  updateInPlace(listenerProto({"127.0.0.1"}));
  EXPECT_FALSE(new_socket3->isOpen());
  EXPECT_TRUE(socket3->isOpen());

  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_CALL(*listener_bar, onDestroy());
}

// Removing an address also closes its sockets that the earlier versions of the listener hold while
// they drain.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, RemoveAddressAfterFilterChainUpdate) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  auto socket2 = expectListenSocket("127.0.0.2:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1", "127.0.0.2"}));

  // A filter chain update duplicates the sockets, while the workers keep listening on the sockets
  // of the replaced listener.
  auto listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  auto* filter_chain = listener_proto.add_filter_chains();
  filter_chain->set_name("bar");
  filter_chain->mutable_filter_chain_match()->mutable_destination_port()->set_value(1234);
  ListenerHandle* listener_foo_update1 = expectListenerOverridden(false, listener_foo);
  auto* duplicated_socket2 = new NiceMock<Network::MockListenSocket>();
  EXPECT_CALL(*socket2, duplicate())
      .WillOnce(Return(ByMove(std::unique_ptr<Network::Socket>(duplicated_socket2))));
  EXPECT_CALL(*worker_, addListener(Optional(_), _, _, _, _));
  auto* drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*drain_timer, enableTimer(_, _));
  EXPECT_TRUE(addOrUpdateListener(listener_proto, "version2"));
  worker_->callAddCompletion();
  // A filter chain only update keeps the version of the listener it updates.
  EXPECT_EQ("", dynamic_cast<ListenerImpl&>(manager_->listeners().front().get()).versionInfo());

  listener_proto.mutable_additional_addresses()->Clear();
  EXPECT_CALL(*worker_,
              stopListenerAddresses(_,
                                    ElementsAre(Pointee(Property(
                                        &Network::Address::Instance::asString, "127.0.0.2:1234"))),
                                    _));
  updateInPlace(listener_proto);
  EXPECT_FALSE(duplicated_socket2->isOpen());
  EXPECT_FALSE(socket2->isOpen());
  EXPECT_TRUE(socket1->isOpen());

  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_CALL(*listener_foo_update1, onDestroy());
}

// Updating the addresses skips the draining dynamic filter chains of the listener, which have no
// draining listener.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest,
       UpdateAddressesWithDrainingDynamicFilterChains) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  auto socket2 = expectListenSocket("127.0.0.2:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1", "127.0.0.2"}));
  auto* filter_chains_drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*filter_chains_drain_timer, enableTimer(_, _));
  manager_->drainFilterChains(dynamic_cast<ListenerImpl&>(manager_->listeners().front().get()),
                              {std::make_shared<NiceMock<Network::MockFilterChain>>()});

  EXPECT_CALL(*worker_, stopListenerAddresses(_, _, _));
  updateInPlace(listenerProto({"127.0.0.1"}));
  EXPECT_FALSE(socket2->isOpen());
  EXPECT_TRUE(socket1->isOpen());

  auto socket3 = expectListenSocket("127.0.0.3:1234");
  updateInPlace(listenerProto({"127.0.0.1", "127.0.0.3"}));
  EXPECT_EQ(socket3, socketFactory(1).getListenSocket(0));

  EXPECT_CALL(*listener_foo, onDestroy());
}

// An address can move from the additional addresses to the listener address when the stats
// prefix does not depend on the listener address.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, ReplaceListenerAddress) {
  startWorkers();
  auto listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  listener_proto.set_stat_prefix("foo");
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  auto socket2 = expectListenSocket("127.0.0.2:1234");
  ListenerHandle* listener_foo = addActiveListener(listener_proto);

  auto new_listener_proto = listenerProto({"127.0.0.2", "127.0.0.3"});
  new_listener_proto.set_stat_prefix("foo");
  auto socket3 = expectListenSocket("127.0.0.3:1234");
  EXPECT_CALL(*socket3->io_handle_, listen(_));
  EXPECT_CALL(*worker_,
              stopListenerAddresses(_,
                                    ElementsAre(Pointee(Property(
                                        &Network::Address::Instance::asString, "127.0.0.1:1234"))),
                                    _));
  Event::MockTimer* drain_timer = updateInPlace(new_listener_proto);
  EXPECT_EQ(socket2, socketFactory(0).getListenSocket(0));
  EXPECT_EQ(socket3, socketFactory(1).getListenSocket(0));
  EXPECT_FALSE(socket1->isOpen());

  EXPECT_CALL(*worker_, removeListenerAddresses(_));
  EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
  drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();

  EXPECT_CALL(*listener_foo, onDestroy());
}

// An address update replacing a warming listener shares the sockets of the active listener.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, ReplaceWarmingListener) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1"}));

  // A filter chain update that waits for the initialization of its added filter chain.
  auto warming_listener_proto = listenerProto({"127.0.0.1"});
  auto* filter_chain = warming_listener_proto.add_filter_chains();
  filter_chain->set_name("bar");
  filter_chain->mutable_filter_chain_match()->mutable_destination_port()->set_value(1234);
  ListenerHandle* listener_foo_update1 = expectListenerOverridden(true, listener_foo);
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(warming_listener_proto));
  checkStats(__LINE__, 1, 1, 0, 1, 1, 0, 0);

  auto new_listener_proto = warming_listener_proto;
  auto* socket_address =
      new_listener_proto.add_additional_addresses()->mutable_address()->mutable_socket_address();
  socket_address->set_address("127.0.0.2");
  socket_address->set_port_value(1234);
  ListenerHandle* listener_foo_update2 = expectListenerOverridden(true, listener_foo);
  auto socket2 = expectListenSocket("127.0.0.2:1234");
  EXPECT_CALL(listener_foo_update2->target_, initialize());
  EXPECT_CALL(*listener_foo_update1, onDestroy());
  EXPECT_TRUE(addOrUpdateListener(new_listener_proto));
  checkStats(__LINE__, 1, 2, 0, 1, 1, 0, 0);

  EXPECT_CALL(*socket2->io_handle_, listen(_));
  EXPECT_CALL(*worker_, addListener(Optional(_), _, _, _, _));
  auto* drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*drain_timer, enableTimer(_, _));
  listener_foo_update2->target_.ready();
  worker_->callAddCompletion();
  checkStats(__LINE__, 1, 2, 0, 0, 1, 0, 0);
  EXPECT_EQ(socket1, socketFactory(0).getListenSocket(0));
  EXPECT_EQ(socket2, socketFactory(1).getListenSocket(0));

  EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
  drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();

  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_CALL(*listener_foo_update2, onDestroy());
}

#ifdef __linux__
// An address update that replaces a warming full update does not take over the sockets of the
// warming listener, which may differ in socket type and options.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, AddressUpdateReplacesWarmingFullUpdate) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1"}));

  // A full update that waits for the initialization of its filter chain.
  auto warming_listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  warming_listener_proto.mutable_per_connection_buffer_limit_bytes()->set_value(1024);
  ListenerHandle* listener_foo_update1 = expectListenerCreate(true, true);
  expectListenSocket("127.0.0.1:1234");
  auto socket2 = expectListenSocket("127.0.0.2:1234");
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(warming_listener_proto));

  EXPECT_CALL(*socket2, duplicate()).Times(0);
  auto new_socket2 = expectListenSocket("127.0.0.2:1234");
  EXPECT_CALL(*listener_foo_update1, onDestroy());
  updateInPlace(listenerProto({"127.0.0.1", "127.0.0.2"}));
  EXPECT_EQ(socket1, socketFactory(0).getListenSocket(0));
  EXPECT_EQ(new_socket2, socketFactory(1).getListenSocket(0));

  EXPECT_CALL(*listener_foo, onDestroy());
}
#endif

// A full update that replaces a warming address update with the addresses of the warming listener
// clones the sockets of the warming listener.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, FullUpdateClonesWarmingAddressUpdateSockets) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1"}));

  // An address update that waits for the initialization of its added filter chain.
  auto warming_listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  auto* filter_chain = warming_listener_proto.add_filter_chains();
  filter_chain->set_name("bar");
  filter_chain->mutable_filter_chain_match()->mutable_destination_port()->set_value(1234);
  ListenerHandle* listener_foo_update1 = expectListenerOverridden(true, listener_foo);
  auto socket2 = expectListenSocket("127.0.0.2:1234");
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(warming_listener_proto));

  auto new_listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  new_listener_proto.mutable_per_connection_buffer_limit_bytes()->set_value(1024);
  ListenerHandle* listener_foo_update2 = expectListenerCreate(false, true);
  EXPECT_CALL(*socket1, duplicate());
  EXPECT_CALL(*socket2, duplicate());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, _, _, _)).Times(0);
  EXPECT_CALL(*listener_foo_update1, onDestroy());
  EXPECT_CALL(*worker_, addListener(Eq(std::nullopt), _, _, _, _));
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(addOrUpdateListener(new_listener_proto));
  checkStats(__LINE__, 1, 2, 0, 0, 1, 1, 0);

  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_CALL(*listener_foo_update2, onDestroy());
}

// An address update that replaces a warming address update takes over the sockets of the addresses
// that the warming listener added, which have not listened yet.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest,
       AddressUpdateTakesOverWarmingAddressUpdateSockets) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1"}));

  // An address update that waits for the initialization of its added filter chain.
  auto warming_listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  auto* filter_chain = warming_listener_proto.add_filter_chains();
  filter_chain->set_name("bar");
  filter_chain->mutable_filter_chain_match()->mutable_destination_port()->set_value(1234);
  ListenerHandle* listener_foo_update1 = expectListenerOverridden(true, listener_foo);
  auto socket2 = expectListenSocket("127.0.0.2:1234");
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(warming_listener_proto));

  EXPECT_CALL(*socket2, duplicate()).Times(0);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, _, _, _)).Times(0);
  EXPECT_CALL(*socket2->io_handle_, listen(_));
  EXPECT_CALL(*listener_foo_update1, onDestroy());
  updateInPlace(listenerProto({"127.0.0.1", "127.0.0.2"}));
  checkStats(__LINE__, 1, 2, 0, 0, 1, 0, 0);
  EXPECT_EQ(socket1, socketFactory(0).getListenSocket(0));
  EXPECT_EQ(socket2, socketFactory(1).getListenSocket(0));

  EXPECT_CALL(*listener_foo, onDestroy());
}

// A filter chain update that replaces a warming address update keeps listening on the sockets of
// the active listener.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, FilterChainUpdateReplacesWarmingAddressUpdate) {
  startWorkers();
  auto listener_proto = listenerProto({"127.0.0.1"});
  listener_proto.mutable_enable_reuse_port()->set_value(false);
  auto socket1 =
      expectListenSocket("127.0.0.1:1234", ListenerComponentFactory::BindType::NoReusePort);
  ListenerHandle* listener_foo = addActiveListener(listener_proto);

  // An address update that waits for the initialization of its added filter chain.
  auto warming_listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  warming_listener_proto.mutable_enable_reuse_port()->set_value(false);
  auto* filter_chain = warming_listener_proto.add_filter_chains();
  filter_chain->set_name("bar");
  filter_chain->mutable_filter_chain_match()->mutable_destination_port()->set_value(1234);
  ListenerHandle* listener_foo_update1 = expectListenerOverridden(true, listener_foo);
  auto socket2 =
      expectListenSocket("127.0.0.2:1234", ListenerComponentFactory::BindType::NoReusePort);
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(warming_listener_proto));

  auto new_listener_proto = listener_proto;
  *new_listener_proto.add_filter_chains() = *filter_chain;
  ListenerHandle* listener_foo_update2 = expectListenerOverridden(false, listener_foo);
  EXPECT_CALL(*socket1, duplicate());
  EXPECT_CALL(*listener_foo_update1, onDestroy());
  EXPECT_CALL(*worker_, addListener(Optional(_), _, _, _, _));
  auto* drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*drain_timer, enableTimer(_, _));
  EXPECT_TRUE(addOrUpdateListener(new_listener_proto));
  worker_->callAddCompletion();
  checkStats(__LINE__, 1, 2, 0, 0, 1, 0, 0);

  EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
  drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();

  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_CALL(*listener_foo_update2, onDestroy());
}

// A full update that replaces a warming address update with the addresses of the active listener
// clones the sockets of the active listener.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, FullUpdateReplacesWarmingAddressUpdate) {
  startWorkers();
  auto listener_proto = listenerProto({"127.0.0.1"});
  listener_proto.mutable_enable_reuse_port()->set_value(false);
  auto socket1 =
      expectListenSocket("127.0.0.1:1234", ListenerComponentFactory::BindType::NoReusePort);
  ListenerHandle* listener_foo = addActiveListener(listener_proto);

  // An address update that waits for the initialization of its added filter chain.
  auto warming_listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  warming_listener_proto.mutable_enable_reuse_port()->set_value(false);
  auto* filter_chain = warming_listener_proto.add_filter_chains();
  filter_chain->set_name("bar");
  filter_chain->mutable_filter_chain_match()->mutable_destination_port()->set_value(1234);
  ListenerHandle* listener_foo_update1 = expectListenerOverridden(true, listener_foo);
  expectListenSocket("127.0.0.2:1234", ListenerComponentFactory::BindType::NoReusePort);
  EXPECT_CALL(listener_foo_update1->target_, initialize());
  EXPECT_TRUE(addOrUpdateListener(warming_listener_proto));

  auto new_listener_proto = listener_proto;
  new_listener_proto.mutable_per_connection_buffer_limit_bytes()->set_value(1024);
  ListenerHandle* listener_foo_update2 = expectListenerCreate(false, true);
  EXPECT_CALL(*socket1, duplicate());
  EXPECT_CALL(*listener_foo_update1, onDestroy());
  EXPECT_CALL(*worker_, addListener(Eq(std::nullopt), _, _, _, _));
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(addOrUpdateListener(new_listener_proto));
  checkStats(__LINE__, 1, 2, 0, 0, 1, 1, 0);

  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_CALL(*listener_foo_update2, onDestroy());
}

TEST_P(ListenerManagerImplInPlaceAddressUpdateTest,
       FullUpdateWithIpv4CompatChangeReplacesWarmingAddressUpdateWithoutReusePort) {
  fullUpdateWithIpv4CompatChangeReplacesWarmingAddressUpdate(/*reuse_port=*/false);
}

#ifdef __linux__
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest,
       FullUpdateWithIpv4CompatChangeReplacesWarmingAddressUpdate) {
  fullUpdateWithIpv4CompatChangeReplacesWarmingAddressUpdate(/*reuse_port=*/true);
}
#endif

TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, BindFailureRejectsUpdate) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1"}));

  EXPECT_CALL(server_.validation_context_, dynamicValidationVisitor());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, _, _, _))
      .WillOnce(Return(ByMove(absl::InvalidArgumentError("cannot bind"))));
  EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(listenerProto({"127.0.0.1", "127.0.0.2"})),
                            EnvoyException, "cannot bind");
  EXPECT_EQ(1, server_.stats_store_.counter("listener_manager.listener_create_failure").value());
  EXPECT_EQ(1, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);
  EXPECT_EQ(1, manager_->listeners().front().get().listenSocketFactories().size());
  EXPECT_TRUE(socket1->isOpen());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// When an added address fails to listen, the update is dropped and the active listener keeps
// serving its addresses. The listener update callbacks learn that the update was dropped, and no
// removal follows.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, ListenFailureKeepsActiveListener) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1"}));
  Network::ListenerConfig& active_listener = manager_->listeners().front().get();
  auto callbacks = std::make_unique<testing::StrictMock<MockListenerUpdateCallbacks>>();
  auto cb_handle = manager_->addListenerUpdateCallbacks(*callbacks);

  EXPECT_CALL(server_.validation_context_, dynamicValidationVisitor());
  auto socket2 = expectListenSocket("127.0.0.2:1234");
  EXPECT_CALL(*socket2->io_handle_, listen(_))
      .WillOnce(Return(Api::SysCallIntResult{-1, EADDRINUSE}));
  EXPECT_CALL(*callbacks, onListenerListenFailure(absl::string_view("foo"), false));
  EXPECT_TRUE(addOrUpdateListener(listenerProto({"127.0.0.1", "127.0.0.2"})));
  EXPECT_EQ(1, server_.stats_store_.counter("listener_manager.listener_create_failure").value());
  checkStats(__LINE__, 1, 1, 0, 0, 1, 0, 0);
  EXPECT_EQ(&active_listener, &manager_->listeners().front().get());
  EXPECT_EQ(1, active_listener.listenSocketFactories().size());
  EXPECT_FALSE(socket2->isOpen());
  EXPECT_TRUE(socket1->isOpen());
  server_.dispatcher_.clearDeferredDeleteList();
  EXPECT_TRUE(socket1->isOpen());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// An update whose init target is ready while the listener initializes, and that then fails to
// listen on an added address, is deleted after its init manager returns.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest,
       ListenFailureWhenInitTargetIsReadyInInitialize) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1"}));

  auto listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  auto* filter_chain = listener_proto.add_filter_chains();
  filter_chain->set_name("bar");
  filter_chain->mutable_filter_chain_match()->mutable_destination_port()->set_value(1234);
  ListenerHandle* listener_foo_update1 = expectListenerOverridden(true, listener_foo);
  listener_foo_update1->target_.expectInitializeWillCallReady();
  auto socket2 = expectListenSocket("127.0.0.2:1234");
  EXPECT_CALL(*socket2->io_handle_, listen(_))
      .WillOnce(Return(Api::SysCallIntResult{-1, EADDRINUSE}));
  EXPECT_TRUE(addOrUpdateListener(listener_proto));
  EXPECT_EQ(1, server_.stats_store_.counter("listener_manager.listener_create_failure").value());
  EXPECT_FALSE(socket2->isOpen());

  EXPECT_CALL(*listener_foo_update1, onDestroy());
  server_.dispatcher_.clearDeferredDeleteList();
  EXPECT_TRUE(socket1->isOpen());

  EXPECT_CALL(*listener_foo, onDestroy());
}

TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, DuplicateAddressRejectsUpdate) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1"}));
  auto bar_listener_proto = listenerProto({"127.0.0.2"});
  bar_listener_proto.set_name("bar");
  auto socket2 = expectListenSocket("127.0.0.2:1234");
  ListenerHandle* listener_bar = addActiveListener(bar_listener_proto);

  EXPECT_CALL(server_.validation_context_, dynamicValidationVisitor());
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, _, _, _)).Times(0);
  EXPECT_THROW_WITH_REGEX(addOrUpdateListener(listenerProto({"127.0.0.1", "127.0.0.2"})),
                          EnvoyException, "'foo' has duplicate address");

  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_CALL(*listener_bar, onDestroy());
}

TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, InvalidAddedAddressRejectsUpdate) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1"}));

  auto new_listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  new_listener_proto.mutable_additional_addresses(0)
      ->mutable_address()
      ->mutable_socket_address()
      ->set_ipv4_compat(true);
  EXPECT_CALL(server_.validation_context_, dynamicValidationVisitor());
  EXPECT_THROW_WITH_REGEX(addOrUpdateListener(new_listener_proto), EnvoyException,
                          "can set ipv4_compat");
  EXPECT_EQ(0, server_.stats_store_.counter("listener_manager.listener_in_place_updated").value());
  EXPECT_TRUE(socket1->isOpen());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// The addresses removed by an in place update are removed on the workers when the drain of the
// replaced listener completes, even if the listener was removed meanwhile.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, RemoveListenerDuringAddressDrain) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  auto socket2 = expectListenSocket("127.0.0.2:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1", "127.0.0.2"}));
  const Network::ListenerConfig& replaced_listener = manager_->listeners().front().get();
  EXPECT_CALL(*worker_, stopListenerAddresses(Ref(replaced_listener), _, _));
  Event::MockTimer* drain_timer = updateInPlace(listenerProto({"127.0.0.1"}));
  EXPECT_FALSE(socket2->isOpen());

  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(manager_->removeListener("foo"));
  EXPECT_FALSE(socket1->isOpen());

  EXPECT_CALL(*worker_, removeListenerAddresses(Ref(replaced_listener)));
  EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
  drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_EQ(0, addressesDraining());

  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo->drain_manager_->drain_sequence_completion_();
  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callRemovalCompletion();
  EXPECT_EQ(0UL, manager_->listeners().size());
}

#ifdef __linux__
// A listener that reuses the sockets of a draining listener does not reuse the sockets that a later
// in place update closed.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, FullUpdateSkipsClosedSockets) {
  startWorkers();
  auto socket1 = expectListenSocket("127.0.0.1:1234");
  auto socket2 = expectListenSocket("127.0.0.2:1234");
  ListenerHandle* listener_foo = addActiveListener(listenerProto({"127.0.0.1", "127.0.0.2"}));

  // The listener that the first update replaces shares the socket that the second update closes.
  auto socket3 = expectListenSocket("127.0.0.3:1234");
  updateInPlace(listenerProto({"127.0.0.1", "127.0.0.2", "127.0.0.3"}));
  EXPECT_CALL(*worker_,
              stopListenerAddresses(_,
                                    ElementsAre(Pointee(Property(
                                        &Network::Address::Instance::asString, "127.0.0.2:1234"))),
                                    _));
  updateInPlace(listenerProto({"127.0.0.1", "127.0.0.3"}));
  EXPECT_FALSE(socket2->isOpen());

  auto new_listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  new_listener_proto.mutable_per_connection_buffer_limit_bytes()->set_value(1024);
  ListenerHandle* listener_foo_update3 = expectListenerCreate(false, true);
  EXPECT_CALL(*socket1, duplicate()).Times(0);
  EXPECT_CALL(*socket2, duplicate()).Times(0);
  expectListenSocket("127.0.0.1:1234");
  expectListenSocket("127.0.0.2:1234");
  EXPECT_CALL(*worker_, addListener(Eq(std::nullopt), _, _, _, _));
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(addOrUpdateListener(new_listener_proto));

  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_CALL(*listener_foo_update3, onDestroy());
}
#endif

TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, AddressUpdateRequirements) {
  const auto listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  auto listener = listenerWithBoundAddresses(listener_proto, {"127.0.0.1:1234", "127.0.0.2:1234"});
  EXPECT_EQ(InPlaceUpdate::FilterChainsAndAddresses,
            listener->supportUpdateFilterChain(listenerProto({"127.0.0.1"}), true));
  EXPECT_EQ(InPlaceUpdate::FilterChainsAndAddresses,
            listener->supportUpdateFilterChain(listenerProto({"127.0.0.1", "127.0.0.3"}), true));

  // Fields other than the filter chains and the addresses must not change.
  auto metadata_changed = listenerProto({"127.0.0.1"});
  (*metadata_changed.mutable_metadata()->mutable_filter_metadata())["key"];
  EXPECT_EQ(InPlaceUpdate::None, listener->supportUpdateFilterChain(metadata_changed, true));

  // The stats prefix, derived from the listener address when `stat_prefix` is not set, must not
  // change.
  EXPECT_EQ(InPlaceUpdate::None,
            listener->supportUpdateFilterChain(listenerProto({"127.0.0.2"}), true));

  // The addresses must be distinct TCP socket addresses with a fixed port.
  auto udp_address = listenerProto({"127.0.0.1"});
  udp_address.mutable_address()->mutable_socket_address()->set_protocol(
      envoy::config::core::v3::SocketAddress::UDP);
  EXPECT_EQ(InPlaceUpdate::None, listener->supportUpdateFilterChain(udp_address, true));
  auto udp_additional_address = listenerProto({"127.0.0.1", "127.0.0.3"});
  udp_additional_address.mutable_additional_addresses(0)
      ->mutable_address()
      ->mutable_socket_address()
      ->set_protocol(envoy::config::core::v3::SocketAddress::UDP);
  EXPECT_EQ(InPlaceUpdate::None, listener->supportUpdateFilterChain(udp_additional_address, true));
  auto pipe_address = listenerProto({"127.0.0.1"});
  pipe_address.add_additional_addresses()->mutable_address()->mutable_pipe()->set_path("/foo");
  EXPECT_EQ(InPlaceUpdate::None, listener->supportUpdateFilterChain(pipe_address, true));
  auto invalid_address = listenerProto({"127.0.0.1", "foo"});
  EXPECT_EQ(InPlaceUpdate::None, listener->supportUpdateFilterChain(invalid_address, true));
  EXPECT_EQ(InPlaceUpdate::None, listener->supportUpdateFilterChain(
                                     listenerProto({"127.0.0.1", "127.0.0.3", "127.0.0.3"}), true));
  auto ephemeral_address = listenerProto({"127.0.0.1", "127.0.0.3"});
  ephemeral_address.mutable_additional_addresses(0)
      ->mutable_address()
      ->mutable_socket_address()
      ->set_port_value(0);
  EXPECT_EQ(InPlaceUpdate::None, listener->supportUpdateFilterChain(ephemeral_address, true));

#ifdef __linux__
  // The reuse port setting must not change.
  auto reuse_port_changed = listenerProto({"127.0.0.1"});
  reuse_port_changed.mutable_enable_reuse_port()->set_value(false);
  EXPECT_EQ(InPlaceUpdate::None, listener->supportUpdateFilterChain(reuse_port_changed, true));
#endif

  // A kept address must keep its configuration.
  auto changed_address = listenerProto({"127.0.0.1", "127.0.0.2"});
  changed_address.mutable_additional_addresses(0)
      ->mutable_tcp_keepalive()
      ->mutable_keepalive_probes()
      ->set_value(3);
  EXPECT_EQ(InPlaceUpdate::None, listener->supportUpdateFilterChain(changed_address, true));

  // The connections of the removed addresses must be drained by their drain notification.
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.use_connection_event_drain", "false"}});
  EXPECT_EQ(InPlaceUpdate::None,
            listener->supportUpdateFilterChain(listenerProto({"127.0.0.1"}), true));

  // The runtime guard must be enabled.
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.use_connection_event_drain", "true"},
       {"envoy.reloadable_features.listener_in_place_address_update", "false"}});
  EXPECT_EQ(InPlaceUpdate::None,
            listener->supportUpdateFilterChain(listenerProto({"127.0.0.1"}), true));
}

// The fields other than the filter chains and the addresses must be set the same way and in the
// same order.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, AddressUpdateRequiresOtherFieldsSetTheSameWay) {
  auto listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  for (int name : {1, 2}) {
    auto* socket_option = listener_proto.add_socket_options();
    socket_option->set_level(1);
    socket_option->set_name(name);
    socket_option->set_int_value(1);
  }
  auto listener = listenerWithBoundAddresses(listener_proto, {"127.0.0.1:1234", "127.0.0.2:1234"});
  auto new_listener_proto = listenerProto({"127.0.0.1"});
  *new_listener_proto.mutable_socket_options() = listener_proto.socket_options();
  EXPECT_EQ(InPlaceUpdate::FilterChainsAndAddresses,
            listener->supportUpdateFilterChain(new_listener_proto, true));

  auto reordered_socket_options = new_listener_proto;
  reordered_socket_options.mutable_socket_options()->SwapElements(0, 1);
  EXPECT_EQ(InPlaceUpdate::None,
            listener->supportUpdateFilterChain(reordered_socket_options, true));
  auto keepalive_added = new_listener_proto;
  keepalive_added.mutable_tcp_keepalive();
  EXPECT_EQ(InPlaceUpdate::None, listener->supportUpdateFilterChain(keepalive_added, true));
  auto exact_balance_added = new_listener_proto;
  exact_balance_added.mutable_connection_balance_config()->mutable_exact_balance();
  EXPECT_EQ(InPlaceUpdate::None, listener->supportUpdateFilterChain(exact_balance_added, true));
  auto listener_filters_timeout_disabled = new_listener_proto;
  listener_filters_timeout_disabled.mutable_listener_filters_timeout();
  EXPECT_EQ(InPlaceUpdate::None,
            listener->supportUpdateFilterChain(listener_filters_timeout_disabled, true));
  auto bind_to_port_disabled = new_listener_proto;
  bind_to_port_disabled.mutable_bind_to_port()->set_value(false);
  EXPECT_EQ(InPlaceUpdate::None, listener->supportUpdateFilterChain(bind_to_port_disabled, true));
  auto tcp_backlog_size_zero = new_listener_proto;
  tcp_backlog_size_zero.mutable_tcp_backlog_size()->set_value(0);
  EXPECT_EQ(InPlaceUpdate::None, listener->supportUpdateFilterChain(tcp_backlog_size_zero, true));
}

// The sockets of a listener that does not bind have no I/O handle, so an update that makes it bind
// must replace them with a full update.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, AddressUpdateRequiresSameBindToPort) {
  auto listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  listener_proto.mutable_bind_to_port()->set_value(false);
  auto listener = listenerWithBoundAddresses(listener_proto, {"127.0.0.1:1234", "127.0.0.2:1234"});
  auto new_listener_proto = listenerProto({"127.0.0.1"});
  new_listener_proto.mutable_bind_to_port()->set_value(false);
  EXPECT_EQ(InPlaceUpdate::FilterChainsAndAddresses,
            listener->supportUpdateFilterChain(new_listener_proto, true));
  EXPECT_EQ(InPlaceUpdate::None,
            listener->supportUpdateFilterChain(listenerProto({"127.0.0.1"}), true));
}

TEST_P(ListenerManagerImplInPlaceAddressUpdateTest,
       AddressUpdateRequiresNoConnectionBalanceConfig) {
  auto listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  listener_proto.mutable_connection_balance_config()->mutable_exact_balance();
  auto listener = listenerWithBoundAddresses(listener_proto, {"127.0.0.1:1234", "127.0.0.2:1234"});
  auto new_listener_proto = listenerProto({"127.0.0.1"});
  new_listener_proto.mutable_connection_balance_config()->mutable_exact_balance();
  EXPECT_EQ(InPlaceUpdate::None, listener->supportUpdateFilterChain(new_listener_proto, true));
}

// Each address must have a socket factory bound to it, in any order.
TEST_P(ListenerManagerImplInPlaceAddressUpdateTest, AddressUpdateRequiresMatchingSocketFactories) {
  const auto listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  const auto new_listener_proto = listenerProto({"127.0.0.1"});
  EXPECT_EQ(InPlaceUpdate::None, listenerWithBoundAddresses(listener_proto, {"127.0.0.1:1234"})
                                     ->supportUpdateFilterChain(new_listener_proto, true));
  EXPECT_EQ(InPlaceUpdate::FilterChainsAndAddresses,
            listenerWithBoundAddresses(listener_proto, {"127.0.0.2:1234", "127.0.0.1:1234"})
                ->supportUpdateFilterChain(new_listener_proto, true));
  EXPECT_EQ(InPlaceUpdate::None,
            listenerWithBoundAddresses(listener_proto, {"127.0.0.1:1234", "127.0.0.2:5555"})
                ->supportUpdateFilterChain(new_listener_proto, true));

  auto pipe_listener_proto = listenerProto({"127.0.0.1"});
  pipe_listener_proto.add_additional_addresses()->mutable_address()->mutable_pipe()->set_path(
      "/foo");
  EXPECT_EQ(InPlaceUpdate::None,
            listenerWithBoundAddresses(pipe_listener_proto, {"127.0.0.1:1234", "127.0.0.2:1"})
                ->supportUpdateFilterChain(new_listener_proto, true));

  // The same address twice.
  const auto duplicated_listener_proto = listenerProto({"127.0.0.1", "127.0.0.1"});
  EXPECT_EQ(InPlaceUpdate::None, listenerWithBoundAddresses(duplicated_listener_proto,
                                                            {"127.0.0.1:1234", "127.0.0.1:1234"})
                                     ->supportUpdateFilterChain(new_listener_proto, true));

  // A socket factory bound outside the network namespace of its address.
  auto namespace_listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  namespace_listener_proto.mutable_additional_addresses(0)
      ->mutable_address()
      ->mutable_socket_address()
      ->set_network_namespace_filepath("/var/run/netns/ns1");
  EXPECT_EQ(InPlaceUpdate::None, listenerWithBoundAddresses(namespace_listener_proto,
                                                            {"127.0.0.1:1234", "127.0.0.2:1234"})
                                     ->supportUpdateFilterChain(new_listener_proto, true));

  // An address with port 0, which is bound to an ephemeral port.
  auto ephemeral_listener_proto = listenerProto({"127.0.0.1", "127.0.0.2"});
  ephemeral_listener_proto.mutable_additional_addresses(0)
      ->mutable_address()
      ->mutable_socket_address()
      ->set_port_value(0);
  EXPECT_EQ(InPlaceUpdate::None, listenerWithBoundAddresses(ephemeral_listener_proto,
                                                            {"127.0.0.1:1234", "127.0.0.2:5555"})
                                     ->supportUpdateFilterChain(new_listener_proto, true));
}

class ListenerManagerImplFcdsInPlaceUpdateTest
    : public ListenerManagerImplInPlaceAddressUpdateTest {
public:
  void SetUp() override {
    ListenerManagerImplInPlaceAddressUpdateTest::SetUp();
    if (IsSkipped()) {
      return;
    }
    // The FCDS manager publishes the filter chains to the workers with this callback.
    fcds_tls_update_cb_ =
        new NiceMock<Event::MockSchedulableCallback>(&server_.server_factory_context_->dispatcher_);
    ON_CALL(server_.server_factory_context_->cluster_manager_.subscription_factory_,
            subscriptionFromConfigSource(_, _, _, _, _, _))
        .WillByDefault(
            [this](const envoy::config::core::v3::ConfigSource&, absl::string_view, Stats::Scope&,
                   Config::SubscriptionCallbacks& callbacks, Config::OpaqueResourceDecoderSharedPtr,
                   const Config::SubscriptionOptions&) -> absl::StatusOr<Config::SubscriptionPtr> {
              auto subscription = std::make_unique<NiceMock<Config::MockSubscription>>();
              ON_CALL(*subscription, start(_))
                  .WillByDefault([this, &callbacks](const absl::flat_hash_set<std::string>& names) {
                    fcds_callbacks_[*names.begin()] = &callbacks;
                  });
              return subscription;
            });
  }

  // A listener named foo with an inline filter chain named foo, whose matcher selects the filter
  // chain named port_1_filter_chain for the connections to port 1 and the one named filter_chain
  // for the other connections.
  envoy::config::listener::v3::Listener fcdsListenerProto(absl::string_view port_1_filter_chain,
                                                          absl::string_view filter_chain) {
    auto listener_proto = listenerProto({"127.0.0.1"});
    listener_proto.mutable_fcds_config()->mutable_config_source()->mutable_ads();
    TestUtility::loadFromYaml(fmt::format(R"EOF(
matcher_tree:
  input:
    name: port
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DestinationPortInput
  exact_match_map:
    map:
      "1":
        action:
          name: filter-chain-name
          typed_config:
            "@type": type.googleapis.com/google.protobuf.StringValue
            value: {}
on_no_match:
  action:
    name: filter-chain-name
    typed_config:
      "@type": type.googleapis.com/google.protobuf.StringValue
      value: {}
)EOF",
                                          port_1_filter_chain, filter_chain),
                              *listener_proto.mutable_filter_chain_matcher());
    return listener_proto;
  }

  // Delivers the FCDS filter chain with the name, and returns the context it is built with.
  Configuration::FilterChainFactoryContext& deliverFcdsFilterChain(const std::string& name) {
    Configuration::FilterChainFactoryContext* context = nullptr;
    EXPECT_CALL(listener_factory_, createNetworkFilterFactoryList(_, _))
        .WillOnce([&context](const Protobuf::RepeatedPtrField<envoy::config::listener::v3::Filter>&,
                             Configuration::FilterChainFactoryContext& filter_chain_context)
                      -> absl::StatusOr<Filter::NetworkFilterFactoriesList> {
          context = &filter_chain_context;
          return Filter::NetworkFilterFactoriesList{};
        });
    envoy::config::listener::v3::FilterChain filter_chain;
    filter_chain.set_name(name);
    const auto decoded_resources = TestUtility::decodeResources({filter_chain});
    const Protobuf::RepeatedPtrField<std::string> removed_resources;
    EXPECT_OK(fcds_callbacks_.at(name)->onConfigUpdate(decoded_resources.refvec_, removed_resources,
                                                       "1"));
    fcds_tls_update_cb_->invokeCallback();
    return *context;
  }

  // Adds a local filter chain with the name through the listener manager.
  void addLocalFilterChain(const std::string& name) {
    EXPECT_CALL(listener_factory_, createNetworkFilterFactoryList(_, _))
        .WillOnce(Return(Filter::NetworkFilterFactoriesList{}));
    envoy::config::listener::v3::FilterChain filter_chain;
    filter_chain.set_name(name);
    EXPECT_THAT(manager_->addOrUpdateFilterChain(filter_chain), IsOkAndHolds(true));
  }

  // The listener of fcdsListenerProto() that keeps its connections when FCDS updates a filter
  // chain.
  envoy::config::listener::v3::Listener
  keepingFcdsListenerProto(absl::string_view port_1_filter_chain, absl::string_view filter_chain) {
    auto listener_proto = fcdsListenerProto(port_1_filter_chain, filter_chain);
    listener_proto.mutable_fcds_config()->set_update_mode(
        envoy::config::listener::v3::Listener::FcdsConfig::KEEP_CONNECTIONS);
    return listener_proto;
  }

  // Delivers a version of the FCDS filter chain with the name that differs by its timeout.
  void deliverChangedFcdsFilterChain(const std::string& name, uint32_t connect_timeout_seconds) {
    EXPECT_CALL(listener_factory_, createNetworkFilterFactoryList(_, _))
        .WillOnce(Return(Filter::NetworkFilterFactoriesList{}));
    envoy::config::listener::v3::FilterChain changed;
    changed.set_name(name);
    changed.mutable_transport_socket_connect_timeout()->set_seconds(connect_timeout_seconds);
    const auto decoded_resources = TestUtility::decodeResources({changed});
    EXPECT_OK(fcds_callbacks_.at(name)->onConfigUpdate(
        decoded_resources.refvec_, Protobuf::RepeatedPtrField<std::string>(), "2"));
    fcds_tls_update_cb_->invokeCallback();
  }

  // The owner that a connection of a worker holds for the active FCDS filter chain with the name.
  std::shared_ptr<const void> connectionOnFcdsFilterChain(const std::string& name) {
    return manager_->fcdsSharedFilterChainManager()->activeFilterChain(name)->ownerForConnections();
  }

  // Adds the listener of fcdsListenerProto() and delivers its FCDS filter chains.
  ListenerHandle* addActiveFcdsListener() {
    return addActiveFcdsListener(fcdsListenerProto("dynamic_1", "dynamic_2"));
  }

  // Adds a listener that uses the FCDS filter chains dynamic_1 and dynamic_2, and delivers them.
  ListenerHandle* addActiveFcdsListener(const envoy::config::listener::v3::Listener& proto) {
    expectListenSocket("127.0.0.1:1234");
    ListenerHandle* listener_handle = expectListenerCreate(false, true);
    EXPECT_TRUE(addOrUpdateListener(proto));
    deliverFcdsFilterChain("dynamic_1");
    EXPECT_CALL(*worker_, addListener(Eq(std::nullopt), _, _, _, _));
    dynamic_2_context_ = &deliverFcdsFilterChain("dynamic_2");
    worker_->callAddCompletion();
    return listener_handle;
  }

  uint64_t filterChainsDraining() {
    return server_.stats_store_
        .gauge("listener_manager.total_filter_chains_draining",
               Stats::Gauge::ImportMode::NeverImport)
        .value();
  }

  NiceMock<Event::MockSchedulableCallback>* fcds_tls_update_cb_;
  absl::flat_hash_map<std::string, Config::SubscriptionCallbacks*> fcds_callbacks_;
  Configuration::FilterChainFactoryContext* dynamic_2_context_;
};

// A TCP listener whose filter chains all come from FCDS can be updated in place, unlike a UDP one
// or a listener with only a default filter chain. Without the drain notification, it and a listener
// with inline filter chains keep the in place updates of their filter chains, but not of their
// addresses. Without the runtime guard of the in place address updates, it takes the full update,
// while a listener with inline filter chains keeps the in place updates of its filter chains.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, FcdsListenerUpdateRequirements) {
  auto listener_proto = fcdsListenerProto("dynamic_1", "dynamic_2");
  listener_proto.clear_filter_chains();
  auto listener = listenerWithBoundAddresses(listener_proto, {"127.0.0.1:1234"});
  auto matcher_changed = fcdsListenerProto("dynamic_1", "dynamic_1");
  matcher_changed.clear_filter_chains();
  EXPECT_EQ(InPlaceUpdate::FilterChains, listener->supportUpdateFilterChain(matcher_changed, true));
  auto address_added = listener_proto;
  *address_added.mutable_additional_addresses() =
      listenerProto({"127.0.0.1", "127.0.0.2"}).additional_addresses();
  EXPECT_EQ(InPlaceUpdate::FilterChainsAndAddresses,
            listener->supportUpdateFilterChain(address_added, true));
  auto listener_with_inline_filter_chain =
      listenerWithBoundAddresses(fcdsListenerProto("dynamic_1", "dynamic_2"), {"127.0.0.1:1234"});
  {
    TestScopedRuntime scoped_runtime;
    scoped_runtime.mergeValues({{"envoy.reloadable_features.use_connection_event_drain", "false"}});
    EXPECT_EQ(InPlaceUpdate::FilterChains,
              listener->supportUpdateFilterChain(matcher_changed, true));
    EXPECT_EQ(InPlaceUpdate::None, listener->supportUpdateFilterChain(address_added, true));
    EXPECT_EQ(InPlaceUpdate::FilterChains,
              listener_with_inline_filter_chain->supportUpdateFilterChain(
                  fcdsListenerProto("dynamic_1", "dynamic_1"), true));
  }
  {
    TestScopedRuntime scoped_runtime;
    scoped_runtime.mergeValues(
        {{"envoy.reloadable_features.listener_in_place_address_update", "false"}});
    EXPECT_EQ(InPlaceUpdate::None, listener->supportUpdateFilterChain(matcher_changed, true));
    EXPECT_EQ(InPlaceUpdate::None, listener->supportUpdateFilterChain(address_added, true));
    EXPECT_EQ(InPlaceUpdate::FilterChains,
              listener_with_inline_filter_chain->supportUpdateFilterChain(
                  fcdsListenerProto("dynamic_1", "dynamic_1"), true));
  }

  listener_proto.mutable_address()->mutable_socket_address()->set_protocol(
      envoy::config::core::v3::SocketAddress::UDP);
  auto udp_listener = listenerWithBoundAddresses(listener_proto, {"127.0.0.1:1234"});
  matcher_changed.mutable_address()->mutable_socket_address()->set_protocol(
      envoy::config::core::v3::SocketAddress::UDP);
  EXPECT_EQ(InPlaceUpdate::None, udp_listener->supportUpdateFilterChain(matcher_changed, true));

  auto default_filter_chain_only = listenerProto({"127.0.0.1"});
  *default_filter_chain_only.mutable_default_filter_chain() =
      default_filter_chain_only.filter_chains(0);
  default_filter_chain_only.clear_filter_chains();
  auto default_filter_chain_listener =
      listenerWithBoundAddresses(default_filter_chain_only, {"127.0.0.1:1234"});
  default_filter_chain_only.mutable_default_filter_chain()->set_name("bar");
  EXPECT_EQ(InPlaceUpdate::None, default_filter_chain_listener->supportUpdateFilterChain(
                                     default_filter_chain_only, true));
}

// An FCDS filter chain removed while no worker has a connection on it is released at the first idle
// check instead of at the end of the drain time.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, IdleRemovedFcdsFilterChainIsReleasedAtOnce) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.release_idle_draining_filter_chains", "true"}});
  ON_CALL(server_.options_, drainTime()).WillByDefault(Return(std::chrono::seconds(600)));
  startWorkers();
  ListenerHandle* listener_foo = addActiveFcdsListener();
  // The drain timer is created before the idle check timer, and gmock matches the newest
  // expectation first.
  auto* idle_check_timer = new Event::MockTimer(&server_.dispatcher_);
  auto* drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*drain_timer, enableTimer(std::chrono::milliseconds(600000), _));
  EXPECT_CALL(*idle_check_timer, enableTimer(std::chrono::milliseconds(1000), _));
  Protobuf::RepeatedPtrField<std::string> removed_resources;
  removed_resources.Add(std::string("dynamic_2"));
  EXPECT_OK(fcds_callbacks_.at("dynamic_2")->onConfigUpdate({}, removed_resources, "2"));
  EXPECT_EQ(1, filterChainsDraining());

  EXPECT_CALL(*worker_, countFilterChainConnections(_, _, _))
      .WillOnce(
          [](uint64_t,
             std::shared_ptr<const absl::flat_hash_set<const Network::FilterChain*>> filter_chains,
             std::function<void(uint64_t)> on_count) {
            ASSERT_EQ(1, filter_chains->size());
            EXPECT_EQ("dynamic_2", (*filter_chains->begin())->name());
            on_count(0);
          });
  EXPECT_CALL(*drain_timer, enabled()).WillOnce(Return(true));
  EXPECT_CALL(*drain_timer, disableTimer());
  EXPECT_CALL(*worker_,
              removeFilterChains(
                  _, ElementsAre(Pointee(Property(&Network::FilterChain::name, "dynamic_2"))), _));
  idle_check_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_EQ(0, filterChainsDraining());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// A removed FCDS filter chain that still has a connection is checked again later, and the drain
// timer releases it if the connection stays.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, BusyRemovedFcdsFilterChainKeepsDrainTime) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.release_idle_draining_filter_chains", "true"}});
  ON_CALL(server_.options_, drainTime()).WillByDefault(Return(std::chrono::seconds(600)));
  startWorkers();
  ListenerHandle* listener_foo = addActiveFcdsListener();
  auto* idle_check_timer = new Event::MockTimer(&server_.dispatcher_);
  auto* drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*drain_timer, enableTimer(std::chrono::milliseconds(600000), _));
  EXPECT_CALL(*idle_check_timer, enableTimer(std::chrono::milliseconds(1000), _));
  Protobuf::RepeatedPtrField<std::string> removed_resources;
  removed_resources.Add(std::string("dynamic_2"));
  EXPECT_OK(fcds_callbacks_.at("dynamic_2")->onConfigUpdate({}, removed_resources, "2"));

  EXPECT_CALL(*worker_, countFilterChainConnections(_, _, _))
      .WillOnce([](uint64_t,
                   std::shared_ptr<const absl::flat_hash_set<const Network::FilterChain*>>,
                   std::function<void(uint64_t)> on_count) { on_count(1); });
  EXPECT_CALL(*idle_check_timer, enableTimer(std::chrono::milliseconds(2000), _));
  EXPECT_CALL(*worker_, removeFilterChains(_, _, _)).Times(0);
  idle_check_timer->invokeCallback();
  EXPECT_EQ(1, filterChainsDraining());

  // The next count is still pending when the drain timer releases the filter chain.
  std::function<void(uint64_t)> pending_on_count;
  EXPECT_CALL(*worker_, countFilterChainConnections(_, _, _))
      .WillOnce([&pending_on_count](
                    uint64_t,
                    std::shared_ptr<const absl::flat_hash_set<const Network::FilterChain*>>,
                    std::function<void(uint64_t)> on_count) { pending_on_count = on_count; });
  idle_check_timer->invokeCallback();

  EXPECT_CALL(*worker_,
              removeFilterChains(
                  _, ElementsAre(Pointee(Property(&Network::FilterChain::name, "dynamic_2"))), _));
  drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_EQ(0, filterChainsDraining());

  // A count that arrives after the filter chain was released changes nothing.
  EXPECT_CALL(*worker_, removeFilterChains(_, _, _)).Times(0);
  pending_on_count(0);

  EXPECT_CALL(*listener_foo, onDestroy());
}

// Without the release_idle_draining_filter_chains runtime guard, a removed FCDS filter chain is
// held for the drain time without checking its connections.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest,
       IdleRemovedFcdsFilterChainKeepsDrainTimeWhenGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.release_idle_draining_filter_chains", "false"}});
  ON_CALL(server_.options_, drainTime()).WillByDefault(Return(std::chrono::seconds(600)));
  startWorkers();
  ListenerHandle* listener_foo = addActiveFcdsListener();
  auto* drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*drain_timer, enableTimer(std::chrono::milliseconds(600000), _));
  EXPECT_CALL(*worker_, countFilterChainConnections(_, _, _)).Times(0);
  Protobuf::RepeatedPtrField<std::string> removed_resources;
  removed_resources.Add(std::string("dynamic_2"));
  EXPECT_OK(fcds_callbacks_.at("dynamic_2")->onConfigUpdate({}, removed_resources, "2"));
  EXPECT_EQ(1, filterChainsDraining());

  EXPECT_CALL(*worker_,
              removeFilterChains(
                  _, ElementsAre(Pointee(Property(&Network::FilterChain::name, "dynamic_2"))), _));
  drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_EQ(0, filterChainsDraining());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// A filter chain that a later update uses again is not counted by the idle check of the drain that
// dropped it, and that drain no longer removes it.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, ReaddedFcdsFilterChainIsNotCounted) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.release_idle_draining_filter_chains", "true"}});
  ON_CALL(server_.options_, drainTime()).WillByDefault(Return(std::chrono::seconds(600)));
  startWorkers();
  ListenerHandle* listener_foo = addActiveFcdsListener();
  // The drain timer is created before the idle check timer, and gmock matches the newest
  // expectation first.
  auto* idle_check_timer = new Event::MockTimer(&server_.dispatcher_);
  auto* drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*drain_timer, enableTimer(std::chrono::milliseconds(600000), _));
  EXPECT_CALL(*idle_check_timer, enableTimer(std::chrono::milliseconds(1000), _));
  EXPECT_CALL(server_.validation_context_, dynamicValidationVisitor());
  EXPECT_CALL(*worker_, addListener(Optional(_), _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(fcdsListenerProto("dynamic_1", "dynamic_1")));
  worker_->callAddCompletion();
  EXPECT_EQ(1, filterChainsDraining());
  auto* readded_drain_timer = updateInPlace(fcdsListenerProto("dynamic_1", "dynamic_2"));
  EXPECT_EQ(0, filterChainsDraining());

  EXPECT_CALL(*worker_, countFilterChainConnections(_, _, _))
      .WillOnce(
          [](uint64_t,
             std::shared_ptr<const absl::flat_hash_set<const Network::FilterChain*>> filter_chains,
             std::function<void(uint64_t)> on_count) {
            EXPECT_TRUE(filter_chains->empty());
            on_count(0);
          });
  EXPECT_CALL(*drain_timer, enabled()).WillOnce(Return(true));
  EXPECT_CALL(*drain_timer, disableTimer());
  EXPECT_CALL(*worker_, removeFilterChains(_, IsEmpty(), _));
  idle_check_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();

  EXPECT_CALL(*worker_, removeFilterChains(_, IsEmpty(), _));
  readded_drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_EQ(0, filterChainsDraining());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// An in place update that drops an FCDS filter chain drains the connections of the listener on it,
// without draining the filter chain for the other listeners.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, InPlaceUpdateDrainsDroppedFcdsFilterChain) {
  startWorkers();
  ListenerHandle* listener_foo = addActiveFcdsListener();

  EXPECT_CALL(*worker_,
              onFilterChainDrain(
                  _, ElementsAre(Pointee(Property(&Network::FilterChain::name, "dynamic_2"))), _));
  auto* drain_timer = updateInPlace(fcdsListenerProto("dynamic_1", "dynamic_1"));
  EXPECT_EQ(1, filterChainsDraining());
  EXPECT_FALSE(dynamic_2_context_->drainDecision().drainClose(Network::DrainDirection::All));

  EXPECT_CALL(*worker_,
              removeFilterChains(
                  _, ElementsAre(Pointee(Property(&Network::FilterChain::name, "dynamic_2"))), _));
  drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_EQ(0, filterChainsDraining());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// An in place update of another listener that uses an FCDS filter chain does not keep the
// connections of the listener that dropped it.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest,
       InPlaceUpdateOfOtherListenerDoesNotKeepFcdsFilterChain) {
  startWorkers();
  ListenerHandle* listener_foo = addActiveFcdsListener();
  const auto bar_proto = [this](absl::string_view port_1_filter_chain,
                                absl::string_view filter_chain) {
    auto listener_proto = fcdsListenerProto(port_1_filter_chain, filter_chain);
    listener_proto.set_name("bar");
    listener_proto.mutable_address()->mutable_socket_address()->set_address("127.0.0.2");
    return listener_proto;
  };
  expectListenSocket("127.0.0.2:1234");
  ListenerHandle* listener_bar = addActiveListener(bar_proto("dynamic_1", "dynamic_2"));

  // The update of foo drops dynamic_2, which the update of bar keeps.
  auto* drain_timer = updateInPlace(fcdsListenerProto("dynamic_1", "dynamic_1"));
  auto* bar_drain_timer = updateInPlace(bar_proto("dynamic_2", "dynamic_2"));

  EXPECT_CALL(*worker_,
              removeFilterChains(
                  _, ElementsAre(Pointee(Property(&Network::FilterChain::name, "dynamic_2"))), _));
  drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
  bar_drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();

  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_CALL(*listener_bar, onDestroy());
}

// An in place update that drops an FCDS filter chain that FCDS already removed has nothing to
// drain.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, InPlaceUpdateDropsRemovedFcdsFilterChain) {
  startWorkers();
  ListenerHandle* listener_foo = addActiveFcdsListener();
  auto* removal_drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*removal_drain_timer, enableTimer(_, _));
  Protobuf::RepeatedPtrField<std::string> removed_resources;
  removed_resources.Add(std::string("dynamic_2"));
  EXPECT_OK(fcds_callbacks_.at("dynamic_2")->onConfigUpdate({}, removed_resources, "2"));
  EXPECT_EQ(1, filterChainsDraining());

  auto* drain_timer = updateInPlace(fcdsListenerProto("dynamic_1", "dynamic_1"));
  EXPECT_EQ(1, filterChainsDraining());

  EXPECT_CALL(*worker_,
              removeFilterChains(
                  _, ElementsAre(Pointee(Property(&Network::FilterChain::name, "dynamic_2"))), _));
  removal_drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_CALL(*worker_, removeFilterChains(_, IsEmpty(), _));
  drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_EQ(0, filterChainsDraining());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// While an in place update that keeps both FCDS filter chains drains the previous listener version,
// a replaced and a removed filter chain each drain once, not once per listener version.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, FcdsFilterChainDrainsOncePerListenerTag) {
  startWorkers();
  ListenerHandle* listener_foo = addActiveFcdsListener();
  auto* drain_timer = updateInPlace(fcdsListenerProto("dynamic_2", "dynamic_1"));
  EXPECT_EQ(0, filterChainsDraining());

  // dynamic_1 comes back with a changed body.
  auto* replace_drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*replace_drain_timer, enableTimer(_, _));
  EXPECT_CALL(listener_factory_, createNetworkFilterFactoryList(_, _))
      .WillOnce(Return(Filter::NetworkFilterFactoriesList{}));
  envoy::config::listener::v3::FilterChain changed;
  changed.set_name("dynamic_1");
  changed.mutable_transport_socket_connect_timeout()->set_seconds(5);
  const auto decoded_resources = TestUtility::decodeResources({changed});
  EXPECT_OK(fcds_callbacks_.at("dynamic_1")
                ->onConfigUpdate(decoded_resources.refvec_,
                                 Protobuf::RepeatedPtrField<std::string>(), "2"));
  fcds_tls_update_cb_->invokeCallback();
  EXPECT_EQ(1, filterChainsDraining());

  auto* remove_drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*remove_drain_timer, enableTimer(_, _));
  Protobuf::RepeatedPtrField<std::string> removed_resources;
  removed_resources.Add(std::string("dynamic_2"));
  EXPECT_OK(fcds_callbacks_.at("dynamic_2")->onConfigUpdate({}, removed_resources, "2"));
  EXPECT_EQ(2, filterChainsDraining());

  for (Event::MockTimer* timer : {replace_drain_timer, remove_drain_timer, drain_timer}) {
    EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
    timer->invokeCallback();
    worker_->callDrainFilterChainsComplete();
  }
  EXPECT_EQ(0, filterChainsDraining());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// The drain of an in place update that dropped an FCDS filter chain no longer removes it when a
// later update uses it again, since the listener accepts connections on it again.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, InPlaceUpdateKeepsReaddedFcdsFilterChain) {
  startWorkers();
  ListenerHandle* listener_foo = addActiveFcdsListener();

  auto* drain_timer = updateInPlace(fcdsListenerProto("dynamic_1", "dynamic_1"));
  EXPECT_EQ(1, filterChainsDraining());
  auto* readded_drain_timer = updateInPlace(fcdsListenerProto("dynamic_1", "dynamic_2"));
  EXPECT_EQ(0, filterChainsDraining());
  // A later update that also uses the filter chain does not subtract it from the gauge again.
  auto* later_drain_timer = updateInPlace(fcdsListenerProto("dynamic_2", "dynamic_1"));
  EXPECT_EQ(0, filterChainsDraining());

  for (Event::MockTimer* timer : {drain_timer, readded_drain_timer, later_drain_timer}) {
    EXPECT_CALL(*worker_, removeFilterChains(_, IsEmpty(), _));
    timer->invokeCallback();
    worker_->callDrainFilterChainsComplete();
    EXPECT_EQ(0, filterChainsDraining());
  }

  EXPECT_CALL(*listener_foo, onDestroy());
}

// The drain of an in place update that dropped two FCDS filter chains still removes the one that a
// later update does not use again.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, InPlaceUpdateKeepsOnlyReaddedFcdsFilterChain) {
  startWorkers();
  ListenerHandle* listener_foo = addActiveFcdsListener();

  // The matcher of the first update only selects the inline filter chain.
  auto* drain_timer = updateInPlace(fcdsListenerProto("foo", "foo"));
  EXPECT_EQ(2, filterChainsDraining());
  auto* readded_drain_timer = updateInPlace(fcdsListenerProto("foo", "dynamic_1"));
  EXPECT_EQ(1, filterChainsDraining());

  EXPECT_CALL(*worker_,
              removeFilterChains(
                  _, ElementsAre(Pointee(Property(&Network::FilterChain::name, "dynamic_2"))), _));
  drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_CALL(*worker_, removeFilterChains(_, IsEmpty(), _));
  readded_drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_EQ(0, filterChainsDraining());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// An update that uses a dropped FCDS filter chain again once its drain completed does not keep it,
// since the workers are already removing it.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest,
       InPlaceUpdateAfterDrainDoesNotKeepFcdsFilterChain) {
  startWorkers();
  ListenerHandle* listener_foo = addActiveFcdsListener();
  auto* drain_timer = updateInPlace(fcdsListenerProto("dynamic_1", "dynamic_1"));
  EXPECT_CALL(*worker_,
              removeFilterChains(
                  _, ElementsAre(Pointee(Property(&Network::FilterChain::name, "dynamic_2"))), _));
  drain_timer->invokeCallback();

  auto* readded_drain_timer = updateInPlace(fcdsListenerProto("dynamic_1", "dynamic_2"));
  EXPECT_EQ(1, filterChainsDraining());
  worker_->callDrainFilterChainsComplete();
  EXPECT_EQ(0, filterChainsDraining());

  EXPECT_CALL(*worker_, removeFilterChains(_, IsEmpty(), _));
  readded_drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_EQ(0, filterChainsDraining());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// An FCDS removal of a filter chain that the drain of an in place update holds drains it again for
// the replaced listener, and both drains remove it.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, FcdsRemovalOfDroppedFcdsFilterChainDuringDrain) {
  startWorkers();
  ListenerHandle* listener_foo = addActiveFcdsListener();
  auto* drain_timer = updateInPlace(fcdsListenerProto("dynamic_1", "dynamic_1"));
  EXPECT_EQ(1, filterChainsDraining());

  auto* removal_drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*removal_drain_timer, enableTimer(_, _));
  Protobuf::RepeatedPtrField<std::string> removed_resources;
  removed_resources.Add(std::string("dynamic_2"));
  EXPECT_OK(fcds_callbacks_.at("dynamic_2")->onConfigUpdate({}, removed_resources, "2"));
  EXPECT_EQ(2, filterChainsDraining());

  for (Event::MockTimer* timer : {drain_timer, removal_drain_timer}) {
    EXPECT_CALL(
        *worker_,
        removeFilterChains(
            _, ElementsAre(Pointee(Property(&Network::FilterChain::name, "dynamic_2"))), _));
    timer->invokeCallback();
    worker_->callDrainFilterChainsComplete();
  }
  EXPECT_EQ(0, filterChainsDraining());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// A listener that keeps its connections does not drain an FCDS filter chain that an update
// replaces. The removal of the filter chain drains the active version and the replaced version that
// a connection still uses, but not the one that no connection uses.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, FcdsUpdateKeepsConnectionsOfReplacedFilterChain) {
  startWorkers();
  ListenerHandle* listener_foo =
      addActiveFcdsListener(keepingFcdsListenerProto("dynamic_1", "dynamic_2"));
  const std::shared_ptr<const void> connection = connectionOnFcdsFilterChain("dynamic_1");
  ASSERT_NE(connection, nullptr);

  deliverChangedFcdsFilterChain("dynamic_1", 5);
  EXPECT_EQ(0, filterChainsDraining());
  deliverChangedFcdsFilterChain("dynamic_1", 6);
  EXPECT_EQ(0, filterChainsDraining());

  std::vector<Event::MockTimer*> drain_timers;
  for (int i = 0; i < 2; i++) {
    drain_timers.push_back(new Event::MockTimer(&server_.dispatcher_));
    EXPECT_CALL(*drain_timers.back(), enableTimer(_, _));
  }
  EXPECT_CALL(*worker_,
              onFilterChainDrain(
                  _, ElementsAre(Pointee(Property(&Network::FilterChain::name, "dynamic_1"))), _))
      .Times(2);
  Protobuf::RepeatedPtrField<std::string> removed_resources;
  removed_resources.Add(std::string("dynamic_1"));
  EXPECT_OK(fcds_callbacks_.at("dynamic_1")->onConfigUpdate({}, removed_resources, "3"));
  EXPECT_EQ(2, filterChainsDraining());

  for (Event::MockTimer* timer : drain_timers) {
    EXPECT_CALL(
        *worker_,
        removeFilterChains(
            _, ElementsAre(Pointee(Property(&Network::FilterChain::name, "dynamic_1"))), _));
    timer->invokeCallback();
    worker_->callDrainFilterChainsComplete();
  }
  EXPECT_EQ(0, filterChainsDraining());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// A listener that drains its connections on an update, which is the default, does not keep the
// replaced version of an FCDS filter chain.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, FcdsUpdateDrainsConnectionsByDefault) {
  startWorkers();
  ListenerHandle* listener_foo = addActiveFcdsListener();
  const std::shared_ptr<const void> connection = connectionOnFcdsFilterChain("dynamic_1");

  auto* replace_drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*replace_drain_timer, enableTimer(_, _));
  EXPECT_CALL(*worker_,
              onFilterChainDrain(
                  _, ElementsAre(Pointee(Property(&Network::FilterChain::name, "dynamic_1"))), _));
  deliverChangedFcdsFilterChain("dynamic_1", 5);
  EXPECT_EQ(1, filterChainsDraining());
  EXPECT_THAT(manager_->fcdsSharedFilterChainManager()->retiredFilterChains("dynamic_1"),
              IsEmpty());

  EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
  replace_drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_EQ(0, filterChainsDraining());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// An in place update that drops an FCDS filter chain also drains the replaced versions of it whose
// connections the listener kept.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, InPlaceUpdateDrainsRetiredFcdsFilterChain) {
  startWorkers();
  ListenerHandle* listener_foo =
      addActiveFcdsListener(keepingFcdsListenerProto("dynamic_1", "dynamic_2"));
  const std::shared_ptr<const void> connection = connectionOnFcdsFilterChain("dynamic_2");
  deliverChangedFcdsFilterChain("dynamic_2", 5);
  EXPECT_EQ(0, filterChainsDraining());

  EXPECT_CALL(
      *worker_,
      onFilterChainDrain(_,
                         ElementsAre(Pointee(Property(&Network::FilterChain::name, "dynamic_2")),
                                     Pointee(Property(&Network::FilterChain::name, "dynamic_2"))),
                         _));
  auto* drain_timer = updateInPlace(keepingFcdsListenerProto("dynamic_1", "dynamic_1"));
  EXPECT_EQ(2, filterChainsDraining());

  EXPECT_CALL(
      *worker_,
      removeFilterChains(_,
                         ElementsAre(Pointee(Property(&Network::FilterChain::name, "dynamic_2")),
                                     Pointee(Property(&Network::FilterChain::name, "dynamic_2"))),
                         _));
  drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_EQ(0, filterChainsDraining());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// A change of the FCDS update mode replaces the listener instead of updating it in place.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, FcdsUpdateModeChangeIsNotInPlace) {
  auto listener =
      listenerWithBoundAddresses(fcdsListenerProto("dynamic_1", "dynamic_2"), {"127.0.0.1:1234"});
  EXPECT_EQ(InPlaceUpdate::FilterChains,
            listener->supportUpdateFilterChain(fcdsListenerProto("dynamic_1", "dynamic_1"), true));
  EXPECT_EQ(InPlaceUpdate::None, listener->supportUpdateFilterChain(
                                     keepingFcdsListenerProto("dynamic_1", "dynamic_2"), true));
}

// An in place update drains an FCDS filter chain once, even when several actions of the matcher
// select it.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, InPlaceUpdateDrainsFcdsFilterChainOfActionsOnce) {
  startWorkers();
  ListenerHandle* listener_foo = addActiveFcdsListener();

  auto* drain_timer = updateInPlace(fcdsListenerProto("dynamic_1", "dynamic_1"));
  auto* later_drain_timer = updateInPlace(fcdsListenerProto("dynamic_2", "dynamic_2"));
  EXPECT_EQ(1, filterChainsDraining());

  EXPECT_CALL(*worker_, removeFilterChains(_, IsEmpty(), _));
  drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_CALL(*worker_,
              removeFilterChains(
                  _, ElementsAre(Pointee(Property(&Network::FilterChain::name, "dynamic_1"))), _));
  later_drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_EQ(0, filterChainsDraining());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// A listener without an FCDS config source warms once the local filter chains that it finds are
// added, and the listener update callbacks learn when they are posted to the workers.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, LocalFilterChainsServeListener) {
  startWorkers();
  auto callbacks = std::make_unique<testing::StrictMock<MockListenerUpdateCallbacks>>();
  auto cb_handle = manager_->addListenerUpdateCallbacks(*callbacks);
  EXPECT_CALL(server_.server_factory_context_->cluster_manager_.subscription_factory_,
              subscriptionFromConfigSource(_, _, _, _, _, _))
      .Times(0);
  auto listener_proto = fcdsListenerProto("dynamic_1", "dynamic_2");
  listener_proto.mutable_fcds_config()->clear_config_source();
  expectListenSocket("127.0.0.1:1234");
  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_TRUE(addOrUpdateListener(listener_proto));
  addLocalFilterChain("dynamic_1");
  EXPECT_CALL(*callbacks, onFilterChainAddOrUpdate(absl::string_view("dynamic_1")));
  fcds_tls_update_cb_->invokeCallback();

  EXPECT_CALL(*worker_, addListener(Eq(std::nullopt), _, _, _, _));
  EXPECT_CALL(*callbacks, onListenerAddOrUpdate(absl::string_view("foo"), _));
  addLocalFilterChain("dynamic_2");
  worker_->callAddCompletion();
  EXPECT_CALL(*callbacks, onFilterChainAddOrUpdate(absl::string_view("dynamic_2")));
  fcds_tls_update_cb_->invokeCallback();
  EXPECT_THAT(manager_->listeners().front().get().filterChainManager().filterChainNames(),
              testing::UnorderedElementsAre("foo", "dynamic_1", "dynamic_2"));

  EXPECT_CALL(*listener_foo, onDestroy());
}

// A name that FCDS discovers cannot be written locally, and nothing is removed without a local
// filter chain.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, LocalFilterChainRejectsDiscoveredName) {
  EXPECT_FALSE(manager_->removeFilterChain("dynamic_1"));
  startWorkers();
  ListenerHandle* listener_foo = addActiveFcdsListener();
  envoy::config::listener::v3::FilterChain filter_chain;
  filter_chain.set_name("dynamic_1");
  EXPECT_THAT(manager_->addOrUpdateFilterChain(filter_chain),
              HasStatusMessage("filter chain dynamic_1 is discovered through FCDS"));
  EXPECT_FALSE(manager_->removeFilterChain("dynamic_1"));

  EXPECT_CALL(*listener_foo, onDestroy());
}

// An update that clears the FCDS config source of a listener but keeps its filter chain names is
// rejected, since the active version still holds the names.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, UpdateFromFcdsToLocalFilterChainsIsRejected) {
  startWorkers();
  ListenerHandle* listener_foo = addActiveFcdsListener();
  auto listener_proto = fcdsListenerProto("dynamic_1", "dynamic_2");
  listener_proto.mutable_fcds_config()->clear_config_source();
  EXPECT_CALL(server_.validation_context_, dynamicValidationVisitor());
  EXPECT_THROW_WITH_REGEX(addOrUpdateListener(listener_proto), EnvoyException,
                          "filter chain dynamic_[12] is discovered through FCDS");
  EXPECT_EQ(1, manager_->listeners().size());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// A removed listener keeps its FCDS names until it finished draining.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, DrainingListenerKeepsItsFcdsNames) {
  startWorkers();
  ListenerHandle* listener_foo = addActiveFcdsListener();
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(manager_->removeListener("foo"));
  envoy::config::listener::v3::FilterChain filter_chain;
  filter_chain.set_name("dynamic_1");
  EXPECT_THAT(manager_->addOrUpdateFilterChain(filter_chain),
              HasStatusMessage("filter chain dynamic_1 is discovered through FCDS"));

  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo->drain_manager_->drain_sequence_completion_();
  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callRemovalCompletion();
  // The rejected write kept nothing, so the FCDS manager went away with the listener and the next
  // write creates another one.
  fcds_tls_update_cb_ =
      new NiceMock<Event::MockSchedulableCallback>(&server_.server_factory_context_->dispatcher_);
  addLocalFilterChain("dynamic_1");
}

// A first write of a local filter chain that fails keeps nothing, so the FCDS manager goes away,
// while a failed update keeps the filter chain until its removal, which releases the FCDS manager.
TEST_P(ListenerManagerImplFcdsInPlaceUpdateTest, FailedLocalFilterChainWrites) {
  envoy::config::listener::v3::FilterChain filter_chain;
  filter_chain.set_name("chain");
  EXPECT_CALL(listener_factory_, createNetworkFilterFactoryList(_, _))
      .WillOnce(Return(absl::InvalidArgumentError("bad filter")));
  EXPECT_THAT(manager_->addOrUpdateFilterChain(filter_chain), HasStatusMessage("bad filter"));
  EXPECT_FALSE(manager_->removeFilterChain("chain"));

  testing::MockFunction<void()> fcds_manager_destroyed;
  fcds_tls_update_cb_ = new NiceMock<Event::MockSchedulableCallback>(
      &server_.server_factory_context_->dispatcher_, &fcds_manager_destroyed);
  addLocalFilterChain("chain");
  filter_chain.mutable_transport_socket_connect_timeout()->set_seconds(1);
  EXPECT_CALL(listener_factory_, createNetworkFilterFactoryList(_, _))
      .WillOnce(Return(absl::InvalidArgumentError("bad filter")));
  EXPECT_THAT(manager_->addOrUpdateFilterChain(filter_chain), HasStatusMessage("bad filter"));
  EXPECT_CALL(fcds_manager_destroyed, Call());
  EXPECT_TRUE(manager_->removeFilterChain("chain"));
  EXPECT_FALSE(manager_->removeFilterChain("chain"));
}

// Listener managers and callbacks that predate local filter chains keep their behavior.
TEST_P(ListenerManagerImplTest, FilterChainMethodsHaveDefaults) {
  envoy::config::listener::v3::FilterChain filter_chain;
  filter_chain.set_name("chain");
  EXPECT_THAT(manager_->ListenerManager::addOrUpdateFilterChain(filter_chain),
              HasStatusMessage("filter chains are not supported"));
  EXPECT_FALSE(manager_->ListenerManager::removeFilterChain("chain"));
  testing::StrictMock<MockListenerUpdateCallbacks> callbacks;
  callbacks.ListenerUpdateCallbacks::onFilterChainAddOrUpdate("chain");
}

#ifdef __linux__
class ListenerManagerImplInPlaceAddressUpdateWithTwoWorkersTest
    : public ListenerManagerImplInPlaceAddressUpdateTest {
public:
  void SetUp() override {
    server_.options_.concurrency_ = 2;
    EXPECT_CALL(worker_factory_, createWorker_()).WillOnce(Return(second_worker_));
    ListenerManagerImplInPlaceAddressUpdateTest::SetUp();
    EXPECT_CALL(*second_worker_, onFilterChainDrain(_, _, _)).Times(::testing::AnyNumber());
    EXPECT_CALL(*second_worker_, onListenerAddressesDrain(_, _)).Times(::testing::AnyNumber());
  }

  Event::MockTimer* replaceFilterChain(const std::vector<std::string>& kept_addresses,
                                       Event::MockTimer** idle_check_timer);

  uint64_t filterChainsDraining() {
    return server_.stats_store_
        .gauge("listener_manager.total_filter_chains_draining",
               Stats::Gauge::ImportMode::NeverImport)
        .value();
  }

  MockWorker* second_worker_ = new MockWorker();
  ListenerHandle* listener_foo_ = nullptr;
  std::vector<std::shared_ptr<NiceMock<Network::MockListenSocket>>> sockets_;
};

// The sockets of a removed address are closed once all workers have stopped accepting connections
// on them.
TEST_P(ListenerManagerImplInPlaceAddressUpdateWithTwoWorkersTest, RemoveAddress) {
  EXPECT_CALL(*worker_, start(_, _, _));
  EXPECT_CALL(*second_worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
  std::vector<std::shared_ptr<NiceMock<Network::MockListenSocket>>> sockets;
  for (int i = 0; i < 4; i++) {
    sockets.push_back(std::make_shared<NiceMock<Network::MockListenSocket>>());
  }
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, _))
      .WillOnce(Return(sockets[0]))
      .WillOnce(Return(sockets[1]))
      .WillOnce(Return(sockets[2]))
      .WillOnce(Return(sockets[3]));
  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(*worker_, addListener(Eq(std::nullopt), _, _, _, _));
  EXPECT_CALL(*second_worker_, addListener(Eq(std::nullopt), _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(listenerProto({"127.0.0.1", "127.0.0.2"})));
  worker_->callAddCompletion();
  second_worker_->callAddCompletion();

  std::function<void()> stop_completion;
  std::function<void()> second_stop_completion;
  EXPECT_CALL(*worker_, stopListenerAddresses(_, _, _)).WillOnce(SaveArg<2>(&stop_completion));
  EXPECT_CALL(*second_worker_, stopListenerAddresses(_, _, _))
      .WillOnce(SaveArg<2>(&second_stop_completion));
  EXPECT_CALL(*worker_, addListener(Optional(_), _, _, _, _));
  EXPECT_CALL(*second_worker_, addListener(Optional(_), _, _, _, _));
  EXPECT_CALL(server_.validation_context_, dynamicValidationVisitor());
  auto* drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*drain_timer, enableTimer(_, _));
  EXPECT_TRUE(addOrUpdateListener(listenerProto({"127.0.0.1"})));
  worker_->callAddCompletion();
  second_worker_->callAddCompletion();

  stop_completion();
  EXPECT_TRUE(sockets[2]->isOpen());
  EXPECT_TRUE(sockets[3]->isOpen());
  second_stop_completion();
  EXPECT_FALSE(sockets[2]->isOpen());
  EXPECT_FALSE(sockets[3]->isOpen());
  EXPECT_TRUE(sockets[0]->isOpen());
  EXPECT_TRUE(sockets[1]->isOpen());

  EXPECT_CALL(*listener_foo, onDestroy());
}

// Adds listener foo on 127.0.0.1 and 127.0.0.2 to both workers, then applies an update in place
// that replaces its filter chain foo with bar and keeps the given addresses. It returns the drain
// timer of the replaced listener, and sets the idle check timer when the update drains only filter
// chains.
Event::MockTimer* ListenerManagerImplInPlaceAddressUpdateWithTwoWorkersTest::replaceFilterChain(
    const std::vector<std::string>& kept_addresses, Event::MockTimer** idle_check_timer) {
  EXPECT_CALL(*worker_, start(_, _, _));
  EXPECT_CALL(*second_worker_, start(_, _, _));
  EXPECT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
  for (int i = 0; i < 4; i++) {
    sockets_.push_back(std::make_shared<NiceMock<Network::MockListenSocket>>());
  }
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, _))
      .WillOnce(Return(sockets_[0]))
      .WillOnce(Return(sockets_[1]))
      .WillOnce(Return(sockets_[2]))
      .WillOnce(Return(sockets_[3]));
  listener_foo_ = expectListenerCreate(false, true);
  EXPECT_CALL(*worker_, addListener(Eq(std::nullopt), _, _, _, _));
  EXPECT_CALL(*second_worker_, addListener(Eq(std::nullopt), _, _, _, _));
  EXPECT_TRUE(addOrUpdateListener(listenerProto({"127.0.0.1", "127.0.0.2"})));
  worker_->callAddCompletion();
  second_worker_->callAddCompletion();

  auto listener_proto = listenerProto(kept_addresses);
  listener_proto.mutable_filter_chains(0)->set_name("bar");
  expectFilterChainBuild();
  EXPECT_CALL(server_.validation_context_, dynamicValidationVisitor());
  EXPECT_CALL(*worker_, addListener(Optional(_), _, _, _, _));
  EXPECT_CALL(*second_worker_, addListener(Optional(_), _, _, _, _));
  if (kept_addresses.size() == 1) {
    EXPECT_CALL(*worker_, stopListenerAddresses(_, _, _));
    EXPECT_CALL(*second_worker_, stopListenerAddresses(_, _, _));
  }
  // The drain timer is created before the idle check timer, and gmock matches the newest
  // expectation first.
  if (idle_check_timer != nullptr) {
    *idle_check_timer = new Event::MockTimer(&server_.dispatcher_);
    EXPECT_CALL(**idle_check_timer, enableTimer(std::chrono::milliseconds(1000), _));
  }
  auto* drain_timer = new Event::MockTimer(&server_.dispatcher_);
  EXPECT_CALL(*drain_timer, enableTimer(std::chrono::milliseconds(600000), _));
  EXPECT_TRUE(addOrUpdateListener(listener_proto));
  worker_->callAddCompletion();
  second_worker_->callAddCompletion();
  return drain_timer;
}

// Answers the next count of the worker with the given number of connections.
void expectCount(MockWorker& worker, uint64_t connections) {
  EXPECT_CALL(worker, countFilterChainConnections(_, _, _))
      .WillOnce(
          [connections](uint64_t,
                        std::shared_ptr<const absl::flat_hash_set<const Network::FilterChain*>>,
                        std::function<void(uint64_t)> on_count) { on_count(connections); });
}

// The filter chain that an in place LDS update replaced is checked again while one of the two
// workers has a connection on it, and released early once neither has.
TEST_P(ListenerManagerImplInPlaceAddressUpdateWithTwoWorkersTest,
       ReplacedFilterChainReleasedOnceNoWorkerHasConnections) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.release_idle_draining_filter_chains", "true"}});
  ON_CALL(server_.options_, drainTime()).WillByDefault(Return(std::chrono::seconds(600)));
  Event::MockTimer* idle_check_timer = nullptr;
  Event::MockTimer* drain_timer = replaceFilterChain({"127.0.0.1", "127.0.0.2"}, &idle_check_timer);
  EXPECT_EQ(1, filterChainsDraining());

  expectCount(*worker_, 0);
  expectCount(*second_worker_, 1);
  EXPECT_CALL(*idle_check_timer, enableTimer(std::chrono::milliseconds(2000), _));
  EXPECT_CALL(*worker_, removeFilterChains(_, _, _)).Times(0);
  EXPECT_CALL(*second_worker_, removeFilterChains(_, _, _)).Times(0);
  idle_check_timer->invokeCallback();
  EXPECT_EQ(1, filterChainsDraining());

  expectCount(*worker_, 0);
  expectCount(*second_worker_, 0);
  EXPECT_CALL(*drain_timer, enabled()).WillOnce(Return(true));
  EXPECT_CALL(*drain_timer, disableTimer());
  EXPECT_CALL(
      *worker_,
      removeFilterChains(_, ElementsAre(Pointee(Property(&Network::FilterChain::name, "foo"))), _));
  EXPECT_CALL(
      *second_worker_,
      removeFilterChains(_, ElementsAre(Pointee(Property(&Network::FilterChain::name, "foo"))), _));
  idle_check_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_CALL(*listener_foo_, onDestroy());
  second_worker_->callDrainFilterChainsComplete();
  EXPECT_EQ(0, filterChainsDraining());
}

// A count that arrives from one worker after the drain timer released the filter chain changes
// nothing.
TEST_P(ListenerManagerImplInPlaceAddressUpdateWithTwoWorkersTest,
       CountAfterDrainTimerChangesNothing) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.release_idle_draining_filter_chains", "true"}});
  ON_CALL(server_.options_, drainTime()).WillByDefault(Return(std::chrono::seconds(600)));
  Event::MockTimer* idle_check_timer = nullptr;
  Event::MockTimer* drain_timer = replaceFilterChain({"127.0.0.1", "127.0.0.2"}, &idle_check_timer);

  expectCount(*worker_, 0);
  std::function<void(uint64_t)> pending_on_count;
  EXPECT_CALL(*second_worker_, countFilterChainConnections(_, _, _))
      .WillOnce([&pending_on_count](
                    uint64_t,
                    std::shared_ptr<const absl::flat_hash_set<const Network::FilterChain*>>,
                    std::function<void(uint64_t)> on_count) { pending_on_count = on_count; });
  idle_check_timer->invokeCallback();

  EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
  EXPECT_CALL(*second_worker_, removeFilterChains(_, _, _));
  drain_timer->invokeCallback();
  worker_->callDrainFilterChainsComplete();
  EXPECT_CALL(*listener_foo_, onDestroy());
  second_worker_->callDrainFilterChainsComplete();
  EXPECT_EQ(0, filterChainsDraining());

  EXPECT_CALL(*worker_, removeFilterChains(_, _, _)).Times(0);
  EXPECT_CALL(*second_worker_, removeFilterChains(_, _, _)).Times(0);
  pending_on_count(0);
}

// A count of the worker with a connection that arrives first keeps the filter chain draining.
TEST_P(ListenerManagerImplInPlaceAddressUpdateWithTwoWorkersTest,
       BusyWorkerAnsweringFirstKeepsFilterChainDraining) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.release_idle_draining_filter_chains", "true"}});
  ON_CALL(server_.options_, drainTime()).WillByDefault(Return(std::chrono::seconds(600)));
  Event::MockTimer* idle_check_timer = nullptr;
  replaceFilterChain({"127.0.0.1", "127.0.0.2"}, &idle_check_timer);

  expectCount(*worker_, 1);
  expectCount(*second_worker_, 0);
  EXPECT_CALL(*idle_check_timer, enableTimer(std::chrono::milliseconds(2000), _));
  EXPECT_CALL(*worker_, removeFilterChains(_, _, _)).Times(0);
  EXPECT_CALL(*second_worker_, removeFilterChains(_, _, _)).Times(0);
  idle_check_timer->invokeCallback();
  EXPECT_EQ(1, filterChainsDraining());

  EXPECT_CALL(*listener_foo_, onDestroy());
}

// Counts that arrive after the drain timer fired, while the workers are still removing the filter
// chain, do not remove it again.
TEST_P(ListenerManagerImplInPlaceAddressUpdateWithTwoWorkersTest,
       CountsDuringRemovalChangeNothing) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.release_idle_draining_filter_chains", "true"}});
  ON_CALL(server_.options_, drainTime()).WillByDefault(Return(std::chrono::seconds(600)));
  Event::MockTimer* idle_check_timer = nullptr;
  Event::MockTimer* drain_timer = replaceFilterChain({"127.0.0.1", "127.0.0.2"}, &idle_check_timer);

  std::function<void(uint64_t)> pending_on_count;
  std::function<void(uint64_t)> second_pending_on_count;
  EXPECT_CALL(*worker_, countFilterChainConnections(_, _, _))
      .WillOnce([&pending_on_count](
                    uint64_t,
                    std::shared_ptr<const absl::flat_hash_set<const Network::FilterChain*>>,
                    std::function<void(uint64_t)> on_count) { pending_on_count = on_count; });
  EXPECT_CALL(*second_worker_, countFilterChainConnections(_, _, _))
      .WillOnce(
          [&second_pending_on_count](
              uint64_t, std::shared_ptr<const absl::flat_hash_set<const Network::FilterChain*>>,
              std::function<void(uint64_t)> on_count) { second_pending_on_count = on_count; });
  idle_check_timer->invokeCallback();

  EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
  EXPECT_CALL(*second_worker_, removeFilterChains(_, _, _));
  drain_timer->invokeCallback();

  // The last count finds the drain timer already fired.
  EXPECT_CALL(*drain_timer, enabled()).WillOnce(Return(false));
  EXPECT_CALL(*worker_, removeFilterChains(_, _, _)).Times(0);
  EXPECT_CALL(*second_worker_, removeFilterChains(_, _, _)).Times(0);
  pending_on_count(0);
  second_pending_on_count(0);
  EXPECT_EQ(1, filterChainsDraining());

  worker_->callDrainFilterChainsComplete();
  EXPECT_CALL(*listener_foo_, onDestroy());
  second_worker_->callDrainFilterChainsComplete();
  EXPECT_EQ(0, filterChainsDraining());
}

// An update that removes an address and a filter chain keeps the full drain time without counting
// connections.
TEST_P(ListenerManagerImplInPlaceAddressUpdateWithTwoWorkersTest,
       RemovedAddressAndFilterChainKeepDrainTime) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.release_idle_draining_filter_chains", "true"}});
  ON_CALL(server_.options_, drainTime()).WillByDefault(Return(std::chrono::seconds(600)));
  EXPECT_CALL(*worker_, countFilterChainConnections(_, _, _)).Times(0);
  EXPECT_CALL(*second_worker_, countFilterChainConnections(_, _, _)).Times(0);
  replaceFilterChain({"127.0.0.1"}, nullptr);
  EXPECT_EQ(1, filterChainsDraining());

  EXPECT_CALL(*listener_foo_, onDestroy());
}
#endif

// This test verifies that on default initialization the UDP Packet Writer
// is initialized in passthrough mode. (i.e. by using UdpDefaultWriter).
TEST_P(ListenerManagerImplTest, UdpDefaultWriterConfig) {
  const envoy::config::listener::v3::Listener listener = parseListenerFromV3Yaml(R"EOF(
address:
  socket_address:
    address: 127.0.0.1
    protocol: UDP
    port_value: 1234
    )EOF");
  addOrUpdateListener(listener);
  EXPECT_EQ(1U, manager_->listeners().size());
  Network::SocketSharedPtr listen_socket =
      manager_->listeners().front().get().listenSocketFactories()[0]->getListenSocket(0);
  Network::UdpPacketWriterPtr udp_packet_writer =
      manager_->listeners()
          .front()
          .get()
          .udpListenerConfig()
          ->packetWriterFactory()
          .createUdpPacketWriter(listen_socket->ioHandle(),
                                 manager_->listeners()[0].get().listenerScope(),
                                 server_.dispatcher_, []() {});
  EXPECT_FALSE(udp_packet_writer->isBatchMode());
}

TEST_P(ListenerManagerImplTest, TcpBacklogCustomConfig) {
  const std::string yaml = TestEnvironment::substitute(R"EOF(
    name: TcpBacklogConfigListener
    address:
      socket_address: { address: 127.0.0.1, port_value: 1111 }
    tcp_backlog_size: 100
    filter_chains:
    - filters:
  )EOF",
                                                       Network::Address::IpVersion::v4);

  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, _, _, _));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());
  EXPECT_EQ(100U, manager_->listeners().back().get().tcpBacklogSize());
}

// Regression test: tcp_backlog_size updated via xDS must be applied to the kernel socket.
// When a listener update shares the same address, cloneSocketFactoryFrom() is called instead of
// creating a new socket. Before the fix the copy constructor carried the old factory's
// tcp_backlog_size_, so doFinalPreWorkerInit() would call listen() with the stale value.
TEST_P(ListenerManagerImplTest, TcpBacklogSizeAppliedOnListenerUpdate) {
  // Add a listener with tcp_backlog_size: 100. Workers have not started yet.
  const std::string listener_v1_yaml = TestEnvironment::substitute(R"EOF(
    name: foo
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    tcp_backlog_size: 100
    filter_chains:
    - filters: []
  )EOF",
                                                                   Network::Address::IpVersion::v4);

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_v1_yaml)));
  EXPECT_EQ(1UL, manager_->listeners().size());
  EXPECT_EQ(100U, manager_->listeners().back().get().tcpBacklogSize());

  // Update with tcp_backlog_size: 200 (same address). Workers are still not started so
  // supportUpdateFilterChain() returns InPlaceUpdate::None and the standard path is taken:
  // setupSocketFactoryForListener -> cloneSocketFactoryFrom. The fix ensures the cloned
  // factory is created with the new backlog value (200) rather than the old one (100).
  const std::string listener_v2_yaml = TestEnvironment::substitute(R"EOF(
    name: foo
    address:
      socket_address: { address: 127.0.0.1, port_value: 1234 }
    tcp_backlog_size: 200
    filter_chains:
    - filters: []
  )EOF",
                                                                   Network::Address::IpVersion::v4);

  auto* duplicated_socket = new NiceMock<Network::MockListenSocket>();
  EXPECT_CALL(*listener_factory_.socket_, duplicate())
      .WillOnce(Return(ByMove(std::unique_ptr<Network::Socket>(duplicated_socket))));
  ListenerHandle* listener_foo_update = expectListenerCreate(false, true);
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_v2_yaml)));
  EXPECT_EQ(1UL, manager_->listeners().size());
  EXPECT_EQ(200U, manager_->listeners().back().get().tcpBacklogSize());

  // Starting workers triggers doFinalPreWorkerInit() on the updated listener, which calls
  // listen() on the duplicated socket. Verify the new backlog (200) reaches the kernel —
  // this is the observable behavior the fix enables.
  EXPECT_CALL(*duplicated_socket->io_handle_, listen(200))
      .WillOnce(Return(Api::SysCallIntResult{0, 0}));
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_TRUE(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()).ok());
  worker_->callAddCompletion();

  EXPECT_CALL(*listener_foo_update, onDestroy());
}

TEST_P(ListenerManagerImplTest, WorkersStartedCallbackCalled) {
  InSequence s;

  EXPECT_CALL(*worker_, start(_, _, _));
  EXPECT_CALL(callback_, Call());
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
}

TEST(ListenerEnableReusePortTest, All) {
  Server::MockInstance server;
  const bool expected_reuse_port =
      ListenerManagerImplTest::default_bind_type == ListenerComponentFactory::BindType::ReusePort;

  {
    envoy::config::listener::v3::Listener config;
    config.mutable_enable_reuse_port()->set_value(false);
    config.mutable_address()->mutable_socket_address()->set_protocol(
        envoy::config::core::v3::SocketAddress::TCP);
    EXPECT_FALSE(
        ListenerImpl::getReusePortOrDefault(server, config, Network::Socket::Type::Stream));
  }
  {
    envoy::config::listener::v3::Listener config;
    config.mutable_enable_reuse_port()->set_value(true);
    config.mutable_address()->mutable_socket_address()->set_protocol(
        envoy::config::core::v3::SocketAddress::TCP);
    EXPECT_EQ(expected_reuse_port,
              ListenerImpl::getReusePortOrDefault(server, config, Network::Socket::Type::Stream));
  }
  {
    envoy::config::listener::v3::Listener config;
    config.set_reuse_port(true);
    config.mutable_address()->mutable_socket_address()->set_protocol(
        envoy::config::core::v3::SocketAddress::TCP);
    EXPECT_EQ(expected_reuse_port,
              ListenerImpl::getReusePortOrDefault(server, config, Network::Socket::Type::Stream));
  }
  {
    envoy::config::listener::v3::Listener config;
    config.mutable_enable_reuse_port()->set_value(false);
    config.set_reuse_port(true);
    config.mutable_address()->mutable_socket_address()->set_protocol(
        envoy::config::core::v3::SocketAddress::TCP);
    EXPECT_FALSE(
        ListenerImpl::getReusePortOrDefault(server, config, Network::Socket::Type::Stream));
  }
  {
    envoy::config::listener::v3::Listener config;
    config.mutable_address()->mutable_socket_address()->set_protocol(
        envoy::config::core::v3::SocketAddress::TCP);
    EXPECT_CALL(server, enableReusePortDefault());
    EXPECT_EQ(expected_reuse_port,
              ListenerImpl::getReusePortOrDefault(server, config, Network::Socket::Type::Stream));
  }
}

TEST_P(ListenerManagerImplWithRealFiltersTest, InvalidExtendConnectionBalanceConfig) {
// Envoy always use ExactBalance at WIN32, so ignore it.
#ifndef WIN32
  auto listener = createIPv4Listener("TCPListener");
  auto* connection_balance_config = listener.mutable_connection_balance_config();
  auto* extend_balance_config = connection_balance_config->mutable_extend_balance();
  extend_balance_config->set_name("envoy.network.connection_balance.test");
  extend_balance_config->mutable_typed_config()->set_type_url(
      "type.googleapis.com/google.protobuf.test");

  auto listener_impl =
      *ListenerImpl::create(listener, "version", *manager_, "foo", true, false,
                            /*hash=*/static_cast<uint64_t>(0), /*serialized_hash=*/0);
  auto socket_factory = std::make_unique<Network::MockListenSocketFactory>();
  Network::Address::InstanceConstSharedPtr address(
      new Network::Address::Ipv4Instance("192.168.0.1", 80, nullptr));
  EXPECT_CALL(*socket_factory, localAddress()).WillOnce(ReturnRef(address));
  EXPECT_EQ(listener_impl->addSocketFactory(std::move(socket_factory)).message(),
            "Didn't find a registered implementation for type: 'google.protobuf.test'");
#endif
}

TEST_P(ListenerManagerImplWithRealFiltersTest, EmptyConnectionBalanceConfig) {
// Envoy always use ExactBalance at WIN32, so ignore it.
#ifndef WIN32
  auto listener = createIPv4Listener("TCPListener");
  listener.mutable_connection_balance_config();

  auto listener_impl =
      *ListenerImpl::create(listener, "version", *manager_, "foo", true, false,
                            /*hash=*/static_cast<uint64_t>(0), /*serialized_hash=*/0);
  auto socket_factory = std::make_unique<Network::MockListenSocketFactory>();
  Network::Address::InstanceConstSharedPtr address(
      new Network::Address::Ipv4Instance("192.168.0.1", 80, nullptr));
  EXPECT_CALL(*socket_factory, localAddress()).WillOnce(ReturnRef(address));
  EXPECT_EQ(listener_impl->addSocketFactory(std::move(socket_factory)).message(),
            "No valid balance type for connection balance");
#endif
}

// Worker CPU affinity uses the Linux process affinity mask, so these tests are Linux-only.
#ifdef __linux__
TEST_P(ListenerManagerImplTest, WorkerCpuAffinityPinsWorkerThreads) {
  server_.bootstrap_.set_enable_worker_cpu_affinity(true);
  // Worker 0 is pinned to the first CPU of the process affinity mask.
  const std::vector<uint32_t> expected = Thread::workerCpuAssignment(1);
  ASSERT_FALSE(expected.empty());
  EXPECT_CALL(*worker_, start(_, _, std::optional<uint32_t>(expected[0])));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
  EXPECT_EQ(1, server_.stats_store_
                   .gauge("listener_manager.workers_pinned", Stats::Gauge::ImportMode::NeverImport)
                   .value());
}

TEST_P(ListenerManagerImplTest, WorkerCpuAffinityDoesNotPinWhenNoCpusAvailable) {
  server_.bootstrap_.set_enable_worker_cpu_affinity(true);
  NiceMock<Api::MockLinuxOsSysCalls> linux_os_sys_calls;
  TestThreadsafeSingletonInjector<Api::LinuxOsSysCallsImpl> linux_os_calls{&linux_os_sys_calls};
  EXPECT_CALL(linux_os_sys_calls, sched_getaffinity(_, _, _))
      .WillOnce(Return(Api::SysCallIntResult{-1, EINVAL}));
  // With no available CPUs the worker keeps its inherited affinity and still starts.
  EXPECT_CALL(*worker_, start(_, _, std::optional<uint32_t>(std::nullopt)));
  EXPECT_LOG_CONTAINS("warn", "no worker could be pinned",
                      ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction())));
  EXPECT_EQ(0, server_.stats_store_
                   .gauge("listener_manager.workers_pinned", Stats::Gauge::ImportMode::NeverImport)
                   .value());
}
#endif

TEST_P(ListenerManagerImplTest, WorkerCpuAffinityDisabledByDefault) {
  // With the bootstrap field unset no worker is pinned and the gauge stays zero.
  EXPECT_CALL(*worker_, start(_, _, std::optional<uint32_t>(std::nullopt)));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
  EXPECT_EQ(0, server_.stats_store_
                   .gauge("listener_manager.workers_pinned", Stats::Gauge::ImportMode::NeverImport)
                   .value());
}

TEST_P(ListenerManagerImplWithRealFiltersTest, CpuLocalityBalanceUsesNopBalancerWhenSupported) {
// CPU locality steering requires Linux reuse port BPF support and worker CPU affinity.
#if defined(__linux__)
  server_.bootstrap_.set_enable_worker_cpu_affinity(true);
  auto listener = createIPv4Listener("TCPListener");
  listener.mutable_enable_reuse_port()->set_value(true);
  listener.mutable_connection_balance_config()->mutable_cpu_locality_balance();
  EXPECT_CALL(os_sys_calls_, supportsReusePortBpfCpuSteering()).WillRepeatedly(Return(true));

  auto listener_impl =
      *ListenerImpl::create(listener, "version", *manager_, "foo", true, false,
                            /*hash=*/static_cast<uint64_t>(0), /*serialized_hash=*/0);
  auto socket_factory = std::make_unique<Network::MockListenSocketFactory>();
  Network::Address::InstanceConstSharedPtr address(
      new Network::Address::Ipv4Instance("192.168.0.1", 80, nullptr));
  EXPECT_CALL(*socket_factory, localAddress()).WillRepeatedly(ReturnRef(address));
  // Steering is active, so no fallback warning is logged.
  EXPECT_LOG_NOT_CONTAINS("warn", "reuse port BPF CPU steering is not active",
                          EXPECT_OK(listener_impl->addSocketFactory(std::move(socket_factory))));
  EXPECT_NE(dynamic_cast<Network::NopConnectionBalancerImpl*>(
                &listener_impl->connectionBalancer(*address)),
            nullptr);
#endif
}

TEST_P(ListenerManagerImplWithRealFiltersTest,
       CpuLocalityBalanceUsesNopBalancerWhenKernelUnsupported) {
// CPU locality steering requires Linux reuse port BPF support and worker CPU affinity.
#if defined(__linux__)
  server_.bootstrap_.set_enable_worker_cpu_affinity(true);
  // Ensure the host has CPUs so the unsupported-kernel branch is taken, not the empty-assignment
  // branch.
  ASSERT_FALSE(Thread::workerCpuAssignment(1).empty());
  auto listener = createIPv4Listener("TCPListener");
  listener.mutable_enable_reuse_port()->set_value(true);
  listener.mutable_connection_balance_config()->mutable_cpu_locality_balance();
  EXPECT_CALL(os_sys_calls_, supportsReusePortBpfCpuSteering()).WillRepeatedly(Return(false));

  auto listener_impl =
      *ListenerImpl::create(listener, "version", *manager_, "foo", true, false,
                            /*hash=*/static_cast<uint64_t>(0), /*serialized_hash=*/0);
  auto socket_factory = std::make_unique<Network::MockListenSocketFactory>();
  Network::Address::InstanceConstSharedPtr address(
      new Network::Address::Ipv4Instance("192.168.0.1", 80, nullptr));
  EXPECT_CALL(*socket_factory, localAddress()).WillRepeatedly(ReturnRef(address));
  EXPECT_LOG_CONTAINS("warn", "reuse port BPF CPU steering is not active",
                      EXPECT_OK(listener_impl->addSocketFactory(std::move(socket_factory))));
  EXPECT_NE(dynamic_cast<Network::NopConnectionBalancerImpl*>(
                &listener_impl->connectionBalancer(*address)),
            nullptr);
#endif
}

TEST_P(ListenerManagerImplWithRealFiltersTest,
       CpuLocalityBalanceUsesNopBalancerWhenReusePortDisabled) {
// CPU locality steering requires Linux reuse port BPF support and worker CPU affinity.
#if defined(__linux__)
  server_.bootstrap_.set_enable_worker_cpu_affinity(true);
  auto listener = createIPv4Listener("TCPListener");
  listener.mutable_enable_reuse_port()->set_value(false);
  listener.mutable_connection_balance_config()->mutable_cpu_locality_balance();
  EXPECT_CALL(os_sys_calls_, supportsReusePortBpfCpuSteering()).WillRepeatedly(Return(true));

  auto listener_impl =
      *ListenerImpl::create(listener, "version", *manager_, "foo", true, false,
                            /*hash=*/static_cast<uint64_t>(0), /*serialized_hash=*/0);
  auto socket_factory = std::make_unique<Network::MockListenSocketFactory>();
  Network::Address::InstanceConstSharedPtr address(
      new Network::Address::Ipv4Instance("192.168.0.1", 80, nullptr));
  EXPECT_CALL(*socket_factory, localAddress()).WillRepeatedly(ReturnRef(address));
  EXPECT_LOG_CONTAINS("warn", "reuse port BPF CPU steering is not active",
                      EXPECT_OK(listener_impl->addSocketFactory(std::move(socket_factory))));
  EXPECT_NE(dynamic_cast<Network::NopConnectionBalancerImpl*>(
                &listener_impl->connectionBalancer(*address)),
            nullptr);
#endif
}

TEST_P(ListenerManagerImplWithRealFiltersTest,
       CpuLocalityBalanceUsesNopBalancerWhenAffinityDisabled) {
// CPU locality steering requires Linux reuse port BPF support and worker CPU affinity.
#if defined(__linux__)
  auto listener = createIPv4Listener("TCPListener");
  listener.mutable_enable_reuse_port()->set_value(true);
  listener.mutable_connection_balance_config()->mutable_cpu_locality_balance();
  EXPECT_CALL(os_sys_calls_, supportsReusePortBpfCpuSteering()).WillRepeatedly(Return(true));

  auto listener_impl =
      *ListenerImpl::create(listener, "version", *manager_, "foo", true, false,
                            /*hash=*/static_cast<uint64_t>(0), /*serialized_hash=*/0);
  auto socket_factory = std::make_unique<Network::MockListenSocketFactory>();
  Network::Address::InstanceConstSharedPtr address(
      new Network::Address::Ipv4Instance("192.168.0.1", 80, nullptr));
  EXPECT_CALL(*socket_factory, localAddress()).WillRepeatedly(ReturnRef(address));
  EXPECT_LOG_CONTAINS("warn", "reuse port BPF CPU steering is not active",
                      EXPECT_OK(listener_impl->addSocketFactory(std::move(socket_factory))));
  EXPECT_NE(dynamic_cast<Network::NopConnectionBalancerImpl*>(
                &listener_impl->connectionBalancer(*address)),
            nullptr);
#endif
}

TEST_P(ListenerManagerImplWithRealFiltersTest, CpuLocalityBalanceInstallsSteeringOption) {
// CPU locality steering requires Linux reuse port BPF support and worker CPU affinity.
#if defined(__linux__)
  server_.bootstrap_.set_enable_worker_cpu_affinity(true);
  EXPECT_CALL(os_sys_calls_, supportsReusePortBpfCpuSteering()).WillRepeatedly(Return(true));
  const std::string yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
enable_reuse_port: true
connection_balance_config:
  cpu_locality_balance: {}
filter_chains:
- name: foo
  filters: []
  )EOF";
  Network::Socket::OptionsSharedPtr captured_options;
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, Network::Socket::Type::Stream, _,
                                 ListenerComponentFactory::BindType::ReusePort, _, 0))
      .WillOnce([this, &captured_options](const Network::Address::InstanceConstSharedPtr&,
                                          Network::Socket::Type,
                                          const Network::Socket::OptionsSharedPtr& options,
                                          ListenerComponentFactory::BindType,
                                          const Network::SocketCreationOptions&, uint32_t) {
        captured_options = options;
        return listener_factory_.socket_;
      });
  EXPECT_CALL(*listener_factory_.socket_, setSocketOption(_, _, _, _))
      .Times(testing::AnyNumber())
      .WillRepeatedly(Return(Api::SysCallIntResult{0, 0}));
  EXPECT_CALL(os_sys_calls_, close(_)).WillRepeatedly(Return(Api::SysCallIntResult{0, errno}));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1u, manager_->listeners().size());
  // The steering program was added to the listen socket options.
  ASSERT_NE(captured_options, nullptr);
  EXPECT_TRUE(
      std::any_of(captured_options->begin(), captured_options->end(), [](const auto& option) {
        return dynamic_cast<const Network::ReusePortBpfCpuSteeringOptionImpl*>(option.get()) !=
               nullptr;
      }));
#endif
}

TEST_P(ListenerManagerImplWithRealFiltersTest,
       CpuLocalityBalanceDoesNotInstallSteeringOptionWhenUnsupported) {
// CPU locality steering requires Linux reuse port BPF support and worker CPU affinity.
#if defined(__linux__)
  server_.bootstrap_.set_enable_worker_cpu_affinity(true);
  EXPECT_CALL(os_sys_calls_, supportsReusePortBpfCpuSteering()).WillRepeatedly(Return(false));
  const std::string yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
enable_reuse_port: true
connection_balance_config:
  cpu_locality_balance: {}
filter_chains:
- name: foo
  filters: []
  )EOF";
  Network::Socket::OptionsSharedPtr captured_options;
  EXPECT_CALL(listener_factory_,
              createListenSocket(_, Network::Socket::Type::Stream, _,
                                 ListenerComponentFactory::BindType::ReusePort, _, 0))
      .WillOnce([this, &captured_options](const Network::Address::InstanceConstSharedPtr&,
                                          Network::Socket::Type,
                                          const Network::Socket::OptionsSharedPtr& options,
                                          ListenerComponentFactory::BindType,
                                          const Network::SocketCreationOptions&, uint32_t) {
        captured_options = options;
        return listener_factory_.socket_;
      });
  EXPECT_CALL(*listener_factory_.socket_, setSocketOption(_, _, _, _))
      .Times(testing::AnyNumber())
      .WillRepeatedly(Return(Api::SysCallIntResult{0, 0}));
  EXPECT_CALL(os_sys_calls_, close(_)).WillRepeatedly(Return(Api::SysCallIntResult{0, errno}));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1u, manager_->listeners().size());
  // No steering program is installed when reuse port BPF CPU steering is unsupported.
  ASSERT_NE(captured_options, nullptr);
  EXPECT_FALSE(
      std::any_of(captured_options->begin(), captured_options->end(), [](const auto& option) {
        return dynamic_cast<const Network::ReusePortBpfCpuSteeringOptionImpl*>(option.get()) !=
               nullptr;
      }));
#endif
}

// Test mock socket interface for custom address testing.
class TestCustomSocketInterface : public Network::SocketInterfaceBase {
public:
  TestCustomSocketInterface() = default;

  // Network::SocketInterface
  Network::IoHandlePtr socket(Network::Socket::Type socket_type, Network::Address::Type addr_type,
                              Network::Address::IpVersion version, bool socket_v6only,
                              const Network::SocketCreationOptions& options) const override {
    if (mock_io_handle_) {
      return std::move(mock_io_handle_);
    }
    UNREFERENCED_PARAMETER(socket_v6only);
    UNREFERENCED_PARAMETER(options);
    // Create a regular socket for testing
    if (socket_type == Network::Socket::Type::Stream && addr_type == Network::Address::Type::Ip) {
      int domain = (version == Network::Address::IpVersion::v4) ? AF_INET : AF_INET6;
      int sock_fd = ::socket(domain, SOCK_STREAM, 0);
      if (sock_fd == -1) {
        return nullptr;
      }
      was_called_ = true;
      return std::make_unique<Network::IoSocketHandleImpl>(sock_fd);
    }
    return nullptr;
  }

  Network::IoHandlePtr socket(Network::Socket::Type socket_type,
                              const Network::Address::InstanceConstSharedPtr addr,
                              const Network::SocketCreationOptions& options) const override {
    if (mock_io_handle_) {
      return std::move(mock_io_handle_);
    }
    // Delegate to the other socket method
    return socket(socket_type, addr->type(),
                  addr->ip() ? addr->ip()->version() : Network::Address::IpVersion::v4, false,
                  options);
  }

  bool ipFamilySupported(int domain) override { return domain == AF_INET || domain == AF_INET6; }

  // Server::Configuration::BootstrapExtensionFactory
  Server::BootstrapExtensionCreationResult
  createBootstrapExtension(const Protobuf::Message& config,
                           Server::Configuration::ServerFactoryContext& context) override {
    UNREFERENCED_PARAMETER(config);
    UNREFERENCED_PARAMETER(context);
    return nullptr; // Not used in test
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return nullptr; // Not used in test
  }

  std::string name() const override { return "test.custom.socket.interface"; }

  // Test helper
  bool wasCalled() const { return was_called_; }
  void resetCalled() { was_called_ = false; }

  void setMockIoHandle(Network::IoHandlePtr&& mock_io_handle) {
    mock_io_handle_ = std::move(mock_io_handle);
  }

private:
  mutable bool was_called_{false};
  mutable Network::IoHandlePtr mock_io_handle_;
};

// Test address that returns a custom socket interface
class TestCustomAddress : public Network::Address::Instance {
public:
  TestCustomAddress(const Network::SocketInterface& custom_interface)
      : address_string_("127.0.0.1:0"), logical_name_("custom://test-address"),
        custom_interface_(custom_interface),
        ipv4_instance_(std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 0)) {}

  // Network::Address::Instance
  bool operator==(const Instance& rhs) const override { return address_string_ == rhs.asString(); }
  Network::Address::Type type() const override { return Network::Address::Type::Ip; }
  const std::string& asString() const override { return address_string_; }
  absl::string_view asStringView() const override { return address_string_; }
  const std::string& logicalName() const override { return logical_name_; }
  const Network::Address::Ip* ip() const override { return ipv4_instance_->ip(); }
  const Network::Address::Pipe* pipe() const override { return nullptr; }
  const Network::Address::EnvoyInternalAddress* envoyInternalAddress() const override {
    return nullptr;
  }
  std::optional<std::string> networkNamespace() const override { return std::nullopt; }
  Network::Address::InstanceConstSharedPtr withNetworkNamespace(absl::string_view) const override {
    return nullptr;
  }
  const sockaddr* sockAddr() const override { return ipv4_instance_->sockAddr(); }
  socklen_t sockAddrLen() const override { return ipv4_instance_->sockAddrLen(); }
  absl::string_view addressType() const override { return "test_custom"; }

  // Return the custom socket interface
  const Network::SocketInterface& socketInterface() const override { return custom_interface_; }

private:
  std::string address_string_;
  std::string logical_name_;
  const Network::SocketInterface& custom_interface_;
  Network::Address::InstanceConstSharedPtr ipv4_instance_;
};

// Test address that returns the default socket interface
class TestDefaultAddress : public Network::Address::Instance {
public:
  TestDefaultAddress()
      : address_string_("127.0.0.1:0"), logical_name_("default://test-address"),
        ipv4_instance_(std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 0)) {}

  // Network::Address::Instance
  bool operator==(const Instance& rhs) const override { return address_string_ == rhs.asString(); }
  Network::Address::Type type() const override { return Network::Address::Type::Ip; }
  const std::string& asString() const override { return address_string_; }
  absl::string_view asStringView() const override { return address_string_; }
  const std::string& logicalName() const override { return logical_name_; }
  const Network::Address::Ip* ip() const override { return ipv4_instance_->ip(); }
  const Network::Address::Pipe* pipe() const override { return nullptr; }
  const Network::Address::EnvoyInternalAddress* envoyInternalAddress() const override {
    return nullptr;
  }
  std::optional<std::string> networkNamespace() const override { return std::nullopt; }
  Network::Address::InstanceConstSharedPtr withNetworkNamespace(absl::string_view) const override {
    return nullptr;
  }
  const sockaddr* sockAddr() const override { return ipv4_instance_->sockAddr(); }
  socklen_t sockAddrLen() const override { return ipv4_instance_->sockAddrLen(); }
  absl::string_view addressType() const override { return "test_default"; }

  // Return the default socket interface
  const Network::SocketInterface& socketInterface() const override {
    return Network::SocketInterfaceSingleton::get();
  }

private:
  std::string address_string_;
  std::string logical_name_;
  Network::Address::InstanceConstSharedPtr ipv4_instance_;
};

TEST_P(ListenerManagerImplTest, CustomSocketInterfaceIsUsedWhenAddressSpecifiesIt) {
  auto custom_interface = std::make_unique<TestCustomSocketInterface>();
  TestCustomSocketInterface* custom_interface_ptr = custom_interface.get();

  auto custom_address = std::make_shared<TestCustomAddress>(*custom_interface);

  // Create listener factory to test the implementation
  ProdListenerComponentFactory real_listener_factory(server_);

  Network::Socket::OptionsSharedPtr options = nullptr;
  Network::SocketCreationOptions creation_options;

  // Verify that the custom address returns the custom interface
  EXPECT_NE(&custom_address->socketInterface(), &Network::SocketInterfaceSingleton::get());

  // The listener factory should use the custom socket interface
  auto socket_result = real_listener_factory.createListenSocket(
      custom_address, Network::Socket::Type::Stream, options,
      ListenerComponentFactory::BindType::NoBind, creation_options, 0 /* worker_index */);

  // The socket creation should succeed
  EXPECT_OK(socket_result);
  if (socket_result.ok()) {
    auto socket = socket_result.value();
    EXPECT_NE(socket, nullptr);
    // Verify the socket was created with the expected address
    EXPECT_EQ(socket->connectionInfoProvider().localAddress()->logicalName(),
              custom_address->logicalName());
  }

  // Verify the custom interface was actually called
  EXPECT_TRUE(custom_interface_ptr->wasCalled());
}

// A socket that another socket interface makes may not set IPV6_V6ONLY or report it, so only the
// sockets of the default interface have their mode compared.
TEST_P(ListenerManagerImplTest, ComparesV6onlyOnlyForDefaultSocketInterface) {
  TestCustomSocketInterface custom_interface;
  EXPECT_EQ(!Network::Address::forceV6(),
            ListenerImpl::comparesV6only(Network::Address::Ipv6Instance("::", 1234)));
  EXPECT_FALSE(
      ListenerImpl::comparesV6only(Network::Address::Ipv6Instance("::", 1234, &custom_interface)));
}

TEST_P(ListenerManagerImplTest, DefaultSocketInterfaceIsUsedWhenAddressUsesDefault) {
  auto default_address = std::make_shared<TestDefaultAddress>();

  // Create listener factory to test the implementation
  ProdListenerComponentFactory real_listener_factory(server_);

  Network::Socket::OptionsSharedPtr options = nullptr;
  Network::SocketCreationOptions creation_options;

  // Verify that the default address returns the default interface
  EXPECT_EQ(&default_address->socketInterface(), &Network::SocketInterfaceSingleton::get());

  // The listener factory should use the standard socket creation path
  auto socket_result = real_listener_factory.createListenSocket(
      default_address, Network::Socket::Type::Stream, options,
      ListenerComponentFactory::BindType::NoBind, creation_options, 0 /* worker_index */);

  // The socket creation should succeed
  EXPECT_OK(socket_result);
  if (socket_result.ok()) {
    auto socket = socket_result.value();
    EXPECT_NE(socket, nullptr);
    // Verify the socket was created with the expected address
    EXPECT_EQ(socket->connectionInfoProvider().localAddress()->logicalName(),
              default_address->logicalName());
  }
}

TEST_P(ListenerManagerImplTest, CustomSocketInterfaceFailureIsHandledGracefully) {
  // Create a failing custom socket interface
  class FailingCustomSocketInterface : public TestCustomSocketInterface {
  public:
    // Don't hide the other overload.
    using TestCustomSocketInterface::socket;
    Network::IoHandlePtr socket(Network::Socket::Type socket_type,
                                const Network::Address::InstanceConstSharedPtr addr,
                                const Network::SocketCreationOptions& options) const override {
      UNREFERENCED_PARAMETER(socket_type);
      UNREFERENCED_PARAMETER(addr);
      UNREFERENCED_PARAMETER(options);
      // Always return nullptr to simulate failure
      return nullptr;
    }
  };

  auto failing_interface = std::make_unique<FailingCustomSocketInterface>();
  auto custom_address = std::make_shared<TestCustomAddress>(*failing_interface);

  // Create listener factory to test the implementation
  ProdListenerComponentFactory real_listener_factory(server_);

  Network::Socket::OptionsSharedPtr options = nullptr;
  Network::SocketCreationOptions creation_options;

  // The listener factory should handle the failure gracefully
  auto socket_result = real_listener_factory.createListenSocket(
      custom_address, Network::Socket::Type::Stream, options,
      ListenerComponentFactory::BindType::NoBind, creation_options, 0 /* worker_index */);

  // The socket creation should fail with the expected error
  EXPECT_THAT(socket_result, HasStatusMessage("failed to create socket using custom interface"));
}

TEST_P(ListenerManagerImplTest, CustomSocketInterfaceTcpListenSocketBindToPort) {
  auto custom_interface = std::make_unique<TestCustomSocketInterface>();
  TestCustomSocketInterface* custom_interface_ptr = custom_interface.get();
  auto custom_address = std::make_shared<TestCustomAddress>(*custom_interface);
  ProdListenerComponentFactory real_listener_factory(server_);

  // Test with BindType::NoBind
  {
    Network::Socket::OptionsSharedPtr options = std::make_shared<Network::Socket::Options>();
    Network::SocketCreationOptions creation_options;

    auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
    EXPECT_CALL(*mock_io_handle, bind(_)).Times(0);
    EXPECT_CALL(*mock_io_handle, listen(_)).Times(0);
    EXPECT_CALL(*mock_io_handle, isOpen()).WillRepeatedly(Return(true));
    custom_interface_ptr->setMockIoHandle(std::move(mock_io_handle));

    auto socket_result = real_listener_factory.createListenSocket(
        custom_address, Network::Socket::Type::Stream, options,
        ListenerComponentFactory::BindType::NoBind, creation_options, 0);
    EXPECT_OK(socket_result);
  }

  // Test with BindType::ReusePort
  {
    Network::Socket::OptionsSharedPtr options = std::make_shared<Network::Socket::Options>();
    Network::SocketCreationOptions creation_options;
    auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();

    // Set default actions for all potentially called methods on MockIoHandle
    ON_CALL(*mock_io_handle, isOpen()).WillByDefault(Return(true));
    ON_CALL(*mock_io_handle, bind(_)).WillByDefault(Return(Api::SysCallIntResult{0, 0}));
    ON_CALL(*mock_io_handle, listen(_)).WillByDefault(Return(Api::SysCallIntResult{0, 0}));
    ON_CALL(*mock_io_handle, localAddress()).WillByDefault(Return(custom_address));

    // Explicit expectations for the test flow
    EXPECT_CALL(*mock_io_handle, isOpen()).Times(testing::AtLeast(1));
    EXPECT_CALL(*mock_io_handle, bind(_));

    // *** Crucially, expect close() to NOT be called ***
    EXPECT_CALL(*mock_io_handle, close()).Times(0);

    custom_interface_ptr->setMockIoHandle(std::move(mock_io_handle));

    auto socket_result = real_listener_factory.createListenSocket(
        custom_address, Network::Socket::Type::Stream, options,
        ListenerComponentFactory::BindType::ReusePort, creation_options, 0);
    EXPECT_OK(socket_result);
  }
}

// Tests for ListenerUpdateCallbacks.
TEST_P(ListenerManagerImplTest, ListenerUpdateCallbacksAddBeforeWorkersStarted) {
  auto callbacks = std::make_unique<NiceMock<MockListenerUpdateCallbacks>>();
  auto cb_handle = manager_->addListenerUpdateCallbacks(*callbacks);

  const std::string yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  name: foo
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, false);
  EXPECT_CALL(*callbacks, onListenerAddOrUpdate(absl::string_view("foo"), _));
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml), "", false);
  EXPECT_EQ(1U, manager_->listeners().size());

  EXPECT_CALL(*listener_foo, onDestroy());
}

TEST_P(ListenerManagerImplTest, ListenerUpdateCallbacksAddAndRemove) {
  auto callbacks = std::make_unique<NiceMock<MockListenerUpdateCallbacks>>();
  auto cb_handle = manager_->addListenerUpdateCallbacks(*callbacks);

  const std::string yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  name: foo
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(*callbacks, onListenerAddOrUpdate(absl::string_view("foo"), _));
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  EXPECT_CALL(*callbacks, onListenerRemoval("foo"));
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_TRUE(manager_->removeListener("foo"));
}

TEST_P(ListenerManagerImplTest, ListenerUpdateCallbacksWarmComplete) {
  auto callbacks = std::make_unique<NiceMock<MockListenerUpdateCallbacks>>();
  auto cb_handle = manager_->addListenerUpdateCallbacks(*callbacks);

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  const std::string yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  name: foo
  )EOF";

  // The callback should NOT be called during add because the listener goes to warming.
  EXPECT_CALL(*callbacks, onListenerAddOrUpdate(_, _)).Times(0);
  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(0U, manager_->listeners().size());
  EXPECT_EQ(1U, manager_->listeners(ListenerManager::WARMING).size());
  testing::Mock::VerifyAndClearExpectations(callbacks.get());

  // The callback should be called when the listener finishes warming.
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_CALL(*callbacks, onListenerAddOrUpdate(absl::string_view("foo"), _));
  listener_foo->target_.ready();
  worker_->callAddCompletion();
  EXPECT_EQ(1U, manager_->listeners().size());

  // Cleanup.
  EXPECT_CALL(*callbacks, onListenerRemoval("foo"));
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_TRUE(manager_->removeListener("foo"));

  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo->drain_manager_->drain_sequence_completion_();

  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callRemovalCompletion();
}

// Listener update callbacks that predate onListenerListenFailure() keep their removal
// callback.
class RemovalRecordingListenerUpdateCallbacks : public ListenerUpdateCallbacks {
public:
  void onListenerAddOrUpdate(absl::string_view, const Network::ListenerConfig&) override {}
  void onListenerRemoval(const std::string& listener_name) override {
    removed_listener_names_.push_back(listener_name);
  }

  std::vector<std::string> removed_listener_names_;
};

TEST_P(ListenerManagerImplTest, ListenerUpdateCallbacksListenFailureAfterWarming) {
  InSequence s;
  auto callbacks = std::make_unique<testing::StrictMock<MockListenerUpdateCallbacks>>();
  auto cb_handle = manager_->addListenerUpdateCallbacks(*callbacks);
  RemovalRecordingListenerUpdateCallbacks callbacks_without_failure_hook;
  auto handle_without_failure_hook =
      manager_->addListenerUpdateCallbacks(callbacks_without_failure_hook);

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  const std::string yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));

  // The removal callbacks get the name after the listener is destroyed.
  EXPECT_CALL(*listener_factory_.socket_->io_handle_, listen(_))
      .WillOnce(Return(Api::SysCallIntResult{-1, 100}));
  EXPECT_CALL(*callbacks, onListenerListenFailure(absl::string_view("foo"), true));
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_CALL(*callbacks, onListenerRemoval("foo"));
  listener_foo->target_.ready();
  EXPECT_THAT(callbacks_without_failure_hook.removed_listener_names_, ElementsAre("foo"));
}

TEST_P(ListenerManagerImplTest, ListenerUpdateCallbacksListenFailureWhenWorkersStart) {
  InSequence s;
  auto callbacks = std::make_unique<testing::StrictMock<MockListenerUpdateCallbacks>>();
  auto cb_handle = manager_->addListenerUpdateCallbacks(*callbacks);

  const std::string yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(*callbacks, onListenerAddOrUpdate(absl::string_view("foo"), _));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));

  EXPECT_CALL(*listener_factory_.socket_->io_handle_, listen(_))
      .WillOnce(Return(Api::SysCallIntResult{-1, 100}));
  EXPECT_CALL(*callbacks, onListenerListenFailure(absl::string_view("foo"), true));
  EXPECT_CALL(*worker_, stopListener(_, _, _));
  EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
  EXPECT_CALL(*callbacks, onListenerRemoval("foo"));
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
  EXPECT_EQ(1, server_.stats_store_.counter("listener_manager.listener_create_failure").value());

  EXPECT_CALL(*worker_, removeListener(_, _));
  listener_foo->drain_manager_->drain_sequence_completion_();
  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callRemovalCompletion();
}

TEST_P(ListenerManagerImplTest, ListenerUpdateCallbacksHandleRAII) {
  auto callbacks = std::make_unique<NiceMock<MockListenerUpdateCallbacks>>();
  auto cb_handle = manager_->addListenerUpdateCallbacks(*callbacks);

  const std::string yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  name: foo
  )EOF";

  // Destroy the handle to unregister the callback.
  cb_handle.reset();

  ListenerHandle* listener_foo = expectListenerCreate(false, false);
  EXPECT_CALL(*callbacks, onListenerAddOrUpdate(_, _)).Times(0);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml), "", false);
  EXPECT_EQ(1U, manager_->listeners().size());

  EXPECT_CALL(*listener_foo, onDestroy());
}

TEST_P(ListenerManagerImplTest, ListenerUpdateCallbacksRemovalDuringIteration) {
  auto callbacks = std::make_unique<NiceMock<MockListenerUpdateCallbacks>>();
  auto cb_handle = manager_->addListenerUpdateCallbacks(*callbacks);

  const std::string yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  name: foo
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(*callbacks, onListenerAddOrUpdate(absl::string_view("foo"), _))
      .WillOnce(
          [&cb_handle](absl::string_view, const Network::ListenerConfig&) { cb_handle.reset(); });
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  // Removal callback should not be called since the handle was destroyed.
  EXPECT_CALL(*callbacks, onListenerRemoval(_)).Times(0);
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_TRUE(manager_->removeListener("foo"));
}

TEST_P(ListenerManagerImplTest, ListenerUpdateCallbacksMultipleCallbacks) {
  auto callbacks1 = std::make_unique<NiceMock<MockListenerUpdateCallbacks>>();
  auto callbacks2 = std::make_unique<NiceMock<MockListenerUpdateCallbacks>>();
  auto cb_handle1 = manager_->addListenerUpdateCallbacks(*callbacks1);
  auto cb_handle2 = manager_->addListenerUpdateCallbacks(*callbacks2);

  const std::string yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  name: foo
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(*callbacks1, onListenerAddOrUpdate(absl::string_view("foo"), _));
  EXPECT_CALL(*callbacks2, onListenerAddOrUpdate(absl::string_view("foo"), _));
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(1U, manager_->listeners().size());

  EXPECT_CALL(*callbacks1, onListenerRemoval("foo"));
  EXPECT_CALL(*callbacks2, onListenerRemoval("foo"));
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_TRUE(manager_->removeListener("foo"));
}

TEST_P(ListenerManagerImplTest, ListenerUpdateCallbacksWarmingListenerRemoval) {
  auto callbacks = std::make_unique<NiceMock<MockListenerUpdateCallbacks>>();
  auto cb_handle = manager_->addListenerUpdateCallbacks(*callbacks);

  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

  const std::string yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  name: foo
  )EOF";

  // Add listener - it goes to warming (not active), so no add callback.
  EXPECT_CALL(*callbacks, onListenerAddOrUpdate(_, _)).Times(0);
  ListenerHandle* listener_foo = expectListenerCreate(true, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(listener_foo->target_, initialize());
  addOrUpdateListener(parseListenerFromV3Yaml(yaml));
  EXPECT_EQ(0U, manager_->listeners().size());
  EXPECT_EQ(1U, manager_->listeners(ListenerManager::WARMING).size());
  testing::Mock::VerifyAndClearExpectations(callbacks.get());

  // Remove the warming listener before it warms. Should still fire the removal callback.
  EXPECT_CALL(*callbacks, onListenerRemoval("foo"));
  EXPECT_CALL(*listener_foo, onDestroy());
  EXPECT_TRUE(manager_->removeListener("foo"));
  EXPECT_EQ(0U, manager_->listeners(ListenerManager::WARMING).size());
}

TEST_P(ListenerManagerImplTest, ListenerUpdateCallbacksInPlaceFilterChainUpdate) {
  InSequence s;

  auto callbacks = std::make_unique<NiceMock<MockListenerUpdateCallbacks>>();
  auto cb_handle = manager_->addListenerUpdateCallbacks(*callbacks);

  const std::string listener_foo_yaml = R"EOF(
name: "foo"
address:
  socket_address:
    address: "127.0.0.1"
    port_value: 1234
filter_chains: {}
  )EOF";

  // Add the initial listener (workers not started, goes directly to active).
  ListenerHandle* listener_foo = expectListenerCreate(false, true);
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  EXPECT_CALL(*callbacks, onListenerAddOrUpdate(absl::string_view("foo"), _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_yaml), "version1", true));
  checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

  // Start workers - the active listener is added to the worker.
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  EXPECT_CALL(*worker_, start(_, _, _));
  ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));
  worker_->callAddCompletion();

  // In-place filter chain update (same address, different filter chain).
  const std::string listener_foo_update1_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters:
  filter_chain_match:
    destination_port: 1234
  )EOF";

  ListenerHandle* listener_foo_update1 = expectListenerOverridden(false);
  EXPECT_CALL(*listener_factory_.socket_, duplicate());
  EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
  auto* timer = new Event::MockTimer(dynamic_cast<Event::MockDispatcher*>(&server_.dispatcher()));
  EXPECT_CALL(*timer, enableTimer(_, _));
  EXPECT_CALL(*callbacks, onListenerAddOrUpdate(absl::string_view("foo"), _));
  EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(listener_foo_update1_yaml)));
  EXPECT_EQ(1UL, manager_->listeners().size());

  worker_->callAddCompletion();

  EXPECT_CALL(*worker_, removeFilterChains(_, _, _));
  timer->invokeCallback();
  EXPECT_CALL(*listener_foo, onDestroy());
  worker_->callDrainFilterChainsComplete();

  EXPECT_EQ(1UL, manager_->listeners().size());
  EXPECT_CALL(*listener_foo_update1, onDestroy());
}

TEST_P(ListenerManagerImplTest, ListenerUpdateCallbacksGetListenerConfig) {
  auto callbacks = std::make_unique<NiceMock<MockListenerUpdateCallbacks>>();
  auto cb_handle = manager_->addListenerUpdateCallbacks(*callbacks);

  const std::string yaml = R"EOF(
name: foo
address:
  socket_address:
    address: 127.0.0.1
    port_value: 1234
filter_chains:
- filters: []
  name: foo
  )EOF";

  ListenerHandle* listener_foo = expectListenerCreate(false, false);
  EXPECT_CALL(*callbacks, onListenerAddOrUpdate(absl::string_view("foo"), _))
      .WillOnce([](absl::string_view, const Network::ListenerConfig& listener_config) {
        EXPECT_EQ("foo", listener_config.name());
      });
  EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0));
  addOrUpdateListener(parseListenerFromV3Yaml(yaml), "", false);
  EXPECT_EQ(1U, manager_->listeners().size());

  EXPECT_CALL(*listener_foo, onDestroy());
}

INSTANTIATE_TEST_SUITE_P(Matcher, ListenerManagerImplTest,
                         ::testing::Combine(::testing::Values(false), ::testing::Bool()));
INSTANTIATE_TEST_SUITE_P(Matcher, ListenerManagerImplWithRealFiltersTest,
                         ::testing::Combine(::testing::Bool(), ::testing::Values(true)));
INSTANTIATE_TEST_SUITE_P(Matcher, ListenerManagerImplWithRealFiltersWorkerRoutingTest,
                         ::testing::Combine(::testing::Bool(), ::testing::Bool()));
INSTANTIATE_TEST_SUITE_P(Matcher, ListenerManagerImplForInPlaceFilterChainUpdateTest,
                         ::testing::Combine(::testing::Values(false), ::testing::Bool()));
INSTANTIATE_TEST_SUITE_P(Matcher, ListenerManagerImplInPlaceAddressUpdateTest,
                         ::testing::Combine(::testing::Values(false), ::testing::Bool()));
INSTANTIATE_TEST_SUITE_P(Matcher, ListenerManagerImplFcdsInPlaceUpdateTest,
                         ::testing::Combine(::testing::Values(false), ::testing::Bool()));
#ifdef __linux__
INSTANTIATE_TEST_SUITE_P(Matcher, ListenerManagerImplInPlaceAddressUpdateWithTwoWorkersTest,
                         ::testing::Combine(::testing::Values(false), ::testing::Bool()));
#endif
INSTANTIATE_TEST_SUITE_P(Matcher, ListenerManagerImplWithDispatcherStatsTest,
                         ::testing::Combine(::testing::Values(false), ::testing::Bool()));

} // namespace
} // namespace Server
} // namespace Envoy
