#pragma once

#include <memory>

#include "envoy/admin/v3/config_dump.pb.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/listener/v3/listener.pb.h"
#include "envoy/config/listener/v3/listener_components.pb.h"

#include "source/common/listener_manager/listener_impl.h"
#include "source/common/listener_manager/listener_manager_impl.h"
#include "source/common/network/listen_socket_impl.h"
#include "source/common/network/socket_option_impl.h"
#include "source/server/configuration_impl.h"

#include "test/mocks/network/mocks.h"
#include "test/mocks/server/drain_manager.h"
#include "test/mocks/server/guard_dog.h"
#include "test/mocks/server/instance.h"
#include "test/mocks/server/listener_component_factory.h"
#include "test/mocks/server/worker.h"
#include "test/mocks/server/worker_factory.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/server/utility.h"
#include "test/test_common/environment.h"
#include "test/test_common/logging.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/threadsafe_singleton_injector.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::InSequence;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;

namespace Envoy {
namespace Server {

class ListenerHandle {
public:
  ListenerHandle(bool need_local_drain_manager = true) {
    if (need_local_drain_manager) {
      drain_manager_ = new MockDrainManager();
      EXPECT_CALL(*drain_manager_, startParentShutdownSequence()).Times(0);
    }
  }
  ~ListenerHandle() { onDestroy(); }

  MOCK_METHOD(void, onDestroy, ());

  Init::ExpectableTargetImpl target_;
  MockDrainManager* drain_manager_{};
  Configuration::FactoryContext* context_{};
};

// Parameterized on (use_matcher, defer_worker_routing_init).
class ListenerManagerImplTest : public testing::TestWithParam<std::tuple<bool, bool>> {
public:
  // reuse_port is the default on Linux for TCP. On other platforms even if set it is disabled
  // and the user is warned. For UDP it's always the default even if not effective.
  static constexpr ListenerComponentFactory::BindType default_bind_type =
#ifdef __linux__
      ListenerComponentFactory::BindType::ReusePort;
#else
      ListenerComponentFactory::BindType::NoReusePort;
#endif

protected:
  ListenerManagerImplTest()
      : listener_factory_ptr_(std::make_unique<NiceMock<MockListenerComponentFactory>>()),
        listener_factory_(*listener_factory_ptr_),
        api_(Api::createApiForTest(server_.api_.random_)), use_matcher_(std::get<0>(GetParam())),
        network_config_provider_manager_(
            std::make_shared<Filter::NetworkFilterConfigProviderManagerImpl>()),
        tcp_listener_config_provider_manager_(
            std::make_shared<Filter::TcpListenerFilterConfigProviderManagerImpl>()),
        quic_listener_config_provider_manager_(
            std::make_shared<Filter::QuicListenerFilterConfigProviderManagerImpl>()) {
    // Once the envoy.restart_features.defer_worker_routing_init flag is deprecated, this suite
    // should no longer be parameterized on it.
    scoped_runtime_.mergeValues({{"envoy.restart_features.defer_worker_routing_init",
                                  std::get<1>(GetParam()) ? "true" : "false"}});
  }

  void SetUp() override {
    ON_CALL(server_, api()).WillByDefault(ReturnRef(*api_));
    ON_CALL(*server_.server_factory_context_, api()).WillByDefault(ReturnRef(*api_));
    // Retires so that a fixture running at concurrency > 1 can supply the remaining workers.
    EXPECT_CALL(worker_factory_, createWorker_()).WillOnce(Return(worker_)).RetiresOnSaturation();
    // Drain notifications are scheduled whenever a listener, its filter chains or its addresses
    // begin draining. They are not the focus of these tests, so allow them in any number.
    EXPECT_CALL(*worker_, onListenerDrain(_, _)).Times(::testing::AnyNumber());
    EXPECT_CALL(*worker_, onFilterChainDrain(_, _, _)).Times(::testing::AnyNumber());
    EXPECT_CALL(*worker_, onListenerAddressesDrain(_, _)).Times(::testing::AnyNumber());
    ON_CALL(server_.validation_context_, staticValidationVisitor())
        .WillByDefault(ReturnRef(validation_visitor));
    ON_CALL(server_.validation_context_, dynamicValidationVisitor())
        .WillByDefault(ReturnRef(validation_visitor));
    manager_ = std::make_unique<ListenerManagerImpl>(server_, std::move(listener_factory_ptr_),
                                                     worker_factory_, enable_dispatcher_stats_,
                                                     server_.quic_stat_names_);

    // Use real filter loading by default.
    ON_CALL(listener_factory_, createNetworkFilterFactoryList(_, _))
        .WillByDefault(
            [this](const Protobuf::RepeatedPtrField<envoy::config::listener::v3::Filter>& filters,
                   Server::Configuration::FilterChainFactoryContext& filter_chain_factory_context) {
              return ProdListenerComponentFactory::createNetworkFilterFactoryListImpl(
                  filters, filter_chain_factory_context, *network_config_provider_manager_);
            });
    ON_CALL(listener_factory_, getTcpListenerConfigProviderManager())
        .WillByDefault(Return(tcp_listener_config_provider_manager_.get()));
    ON_CALL(listener_factory_, getQuicListenerConfigProviderManager())
        .WillByDefault(Return(quic_listener_config_provider_manager_.get()));
    ON_CALL(listener_factory_, createListenerFilterFactoryList(_, _))
        .WillByDefault(
            [this](const Protobuf::RepeatedPtrField<envoy::config::listener::v3::ListenerFilter>&
                       filters,
                   Configuration::ListenerFactoryContext& context)
                -> Filter::ListenerFilterFactoriesList {
              return THROW_OR_RETURN_VALUE(
                  ProdListenerComponentFactory::createListenerFilterFactoryListImpl(
                      filters, context, *listener_factory_.getTcpListenerConfigProviderManager()),
                  Filter::ListenerFilterFactoriesList);
            });
    ON_CALL(listener_factory_, createUdpListenerFilterFactoryList(_, _))
        .WillByDefault(
            [](const Protobuf::RepeatedPtrField<envoy::config::listener::v3::ListenerFilter>&
                   filters,
               Configuration::ListenerFactoryContext& context)
                -> std::vector<Network::UdpListenerFilterFactoryCb> {
              return THROW_OR_RETURN_VALUE(
                  ProdListenerComponentFactory::createUdpListenerFilterFactoryListImpl(filters,
                                                                                       context),
                  std::vector<Network::UdpListenerFilterFactoryCb>);
            });
    ON_CALL(listener_factory_, createQuicListenerFilterFactoryList(_, _))
        .WillByDefault(
            [this](const Protobuf::RepeatedPtrField<envoy::config::listener::v3::ListenerFilter>&
                       filters,
                   Configuration::ListenerFactoryContext& context)
                -> Filter::QuicListenerFilterFactoriesList {
              return THROW_OR_RETURN_VALUE(
                  ProdListenerComponentFactory::createQuicListenerFilterFactoryListImpl(
                      filters, context, *listener_factory_.getQuicListenerConfigProviderManager()),
                  Filter::QuicListenerFilterFactoriesList);
            });
    ON_CALL(listener_factory_, nextListenerTag()).WillByDefault([this]() {
      return listener_tag_++;
    });

    local_address_ = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 1234);
    remote_address_ = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 1234);
    EXPECT_CALL(os_sys_calls_, close(_)).WillRepeatedly(Return(Api::SysCallIntResult{0, errno}));
    EXPECT_CALL(os_sys_calls_, getsockname)
        .WillRepeatedly([this](os_fd_t sockfd, sockaddr* addr, socklen_t* addrlen) {
          return os_sys_calls_actual_.getsockname(sockfd, addr, addrlen);
        });
    EXPECT_CALL(os_sys_calls_, getaddrinfo(_, _, _, _))
        .WillRepeatedly([&](const char* node, const char* service, const struct addrinfo* hints,
                            struct addrinfo** res) {
          return os_sys_calls_actual_.getaddrinfo(node, service, hints, res);
        });
    socket_ = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
  }

  /**
   * This routing sets up an expectation that does various things:
   * 1) Allows us to track listener destruction via filter factory destruction.
   * 2) Allows us to register for init manager handling much like RDS, etc. would do.
   * 3) Stores the factory context for later use.
   * 4) Creates a mock local drain manager for the listener.
   */
  ListenerHandle* expectListenerCreate(bool need_init, bool added_via_api,
                                       envoy::config::listener::v3::Listener::DrainType drain_type =
                                           envoy::config::listener::v3::Listener::DEFAULT) {
    if (added_via_api) {
      EXPECT_CALL(server_.validation_context_, staticValidationVisitor()).Times(0);
      EXPECT_CALL(server_.validation_context_, dynamicValidationVisitor());
    } else {
      EXPECT_CALL(server_.validation_context_, staticValidationVisitor());
      EXPECT_CALL(server_.validation_context_, dynamicValidationVisitor()).Times(0);
    }
    auto raw_listener = new ListenerHandle();
    EXPECT_CALL(listener_factory_, createDrainManager_(drain_type))
        .WillOnce(Return(raw_listener->drain_manager_));
    EXPECT_CALL(listener_factory_, createNetworkFilterFactoryList(_, _))
        .WillOnce(
            [raw_listener, need_init](
                const Protobuf::RepeatedPtrField<envoy::config::listener::v3::Filter>&,
                Server::Configuration::FilterChainFactoryContext& filter_chain_factory_context) {
              std::shared_ptr<ListenerHandle> notifier(raw_listener);
              raw_listener->context_ = &filter_chain_factory_context;
              if (need_init) {
                filter_chain_factory_context.initManager().add(notifier->target_);
              }

              Filter::NetworkFilterFactoriesList factories;
              factories.push_back(
                  std::make_unique<Config::TestExtensionConfigProvider<Network::FilterFactoryCb>>(
                      [notifier](Network::FilterManager&) -> void {}));
              return factories;
            });

    return raw_listener;
  }

  ListenerHandle* expectListenerOverridden(bool need_init, ListenerHandle* origin = nullptr) {
    auto raw_listener = new ListenerHandle(false);
    // Simulate ListenerImpl: drain manager is copied from origin.
    if (origin != nullptr) {
      raw_listener->drain_manager_ = origin->drain_manager_;
    }
    // Overridden listener is always added by api.
    EXPECT_CALL(server_.validation_context_, staticValidationVisitor()).Times(0);
    EXPECT_CALL(server_.validation_context_, dynamicValidationVisitor());

    EXPECT_CALL(listener_factory_, createNetworkFilterFactoryList(_, _))
        .WillOnce(
            [raw_listener, need_init](
                const Protobuf::RepeatedPtrField<envoy::config::listener::v3::Filter>&,
                Server::Configuration::FilterChainFactoryContext& filter_chain_factory_context) {
              std::shared_ptr<ListenerHandle> notifier(raw_listener);
              raw_listener->context_ = &filter_chain_factory_context;
              if (need_init) {
                filter_chain_factory_context.initManager().add(notifier->target_);
              }

              Filter::NetworkFilterFactoriesList factories;
              factories.push_back(
                  std::make_unique<Config::TestExtensionConfigProvider<Network::FilterFactoryCb>>(
                      [notifier](Network::FilterManager&) -> void {}));
              return factories;
            });

    return raw_listener;
  }

  const Network::FilterChain*
  findFilterChain(uint16_t destination_port, const std::string& destination_address,
                  const std::string& server_name, const std::string& transport_protocol,
                  const std::vector<std::string>& application_protocols,
                  const std::string& source_address, uint16_t source_port,
                  std::string direct_source_address = "") {
    if (absl::StartsWith(destination_address, "/")) {
      local_address_ = *Network::Address::PipeInstance::create(destination_address);
    } else {
      local_address_ =
          Network::Utility::parseInternetAddressNoThrow(destination_address, destination_port);
    }
    socket_->connection_info_provider_->setLocalAddress(local_address_);

    socket_->connection_info_provider_->setRequestedServerName(server_name);
    ON_CALL(*socket_, requestedServerName()).WillByDefault(Return(absl::string_view(server_name)));
    ON_CALL(*socket_, detectedTransportProtocol())
        .WillByDefault(Return(absl::string_view(transport_protocol)));
    ON_CALL(*socket_, requestedApplicationProtocols())
        .WillByDefault(ReturnRef(application_protocols));

    if (absl::StartsWith(source_address, "/")) {
      remote_address_ = *Network::Address::PipeInstance::create(source_address);
    } else {
      remote_address_ = Network::Utility::parseInternetAddressNoThrow(source_address, source_port);
    }
    socket_->connection_info_provider_->setRemoteAddress(remote_address_);

    if (direct_source_address.empty()) {
      direct_source_address = source_address;
    }
    if (absl::StartsWith(direct_source_address, "/")) {
      direct_remote_address_ = *Network::Address::PipeInstance::create(direct_source_address);
    } else {
      direct_remote_address_ =
          Network::Utility::parseInternetAddressNoThrow(direct_source_address, source_port);
    }
    socket_->connection_info_provider_->setDirectRemoteAddressForTest(direct_remote_address_);

    return manager_->listeners().back().get().filterChainManager().findFilterChain(*socket_,
                                                                                   stream_info_);
  }

  /**
   * Validate that createListenSocket is called once with the expected options.
   */
  void
  expectCreateListenSocket(const envoy::config::core::v3::SocketOption::SocketState& expected_state,
                           Network::Socket::Options::size_type expected_num_options,
                           ListenerComponentFactory::BindType bind_type = default_bind_type,
                           uint32_t worker_index = 0) {
    EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, bind_type, _, worker_index))
        .WillOnce([this, expected_num_options, &expected_state](
                      const Network::Address::InstanceConstSharedPtr&, Network::Socket::Type,
                      const Network::Socket::OptionsSharedPtr& options,
                      ListenerComponentFactory::BindType, const Network::SocketCreationOptions&,
                      uint32_t) -> Network::SocketSharedPtr {
          if (expected_num_options == 0) {
            EXPECT_EQ(options.get(), nullptr);
          } else {
            EXPECT_NE(options.get(), nullptr);
            EXPECT_EQ(options->size(), expected_num_options);
            EXPECT_TRUE(
                Network::Socket::applyOptions(options, *listener_factory_.socket_, expected_state));
          }
          return listener_factory_.socket_;
        })
        .RetiresOnSaturation();
  }

  /**
   * Validate that setSocketOption() is called the expected number of times with the expected
   * options.
   */
  void expectSetsockopt(int expected_sockopt_level, int expected_sockopt_name, int expected_value,
                        uint32_t expected_num_calls = 1) {
    EXPECT_CALL(*listener_factory_.socket_,
                setSocketOption(expected_sockopt_level, expected_sockopt_name, _, sizeof(int)))
        .Times(expected_num_calls)
        .WillRepeatedly(
            [expected_value](int, int, const void* optval, socklen_t) -> Api::SysCallIntResult {
              EXPECT_EQ(expected_value, *static_cast<const int*>(optval));
              return {0, 0};
            });
  }

  void checkStats(int line_num, uint64_t added, uint64_t modified, uint64_t removed,
                  uint64_t warming, uint64_t active, uint64_t draining,
                  uint64_t draining_filter_chains) {
    SCOPED_TRACE(line_num);

    EXPECT_EQ(added, server_.stats_store_.counter("listener_manager.listener_added").value());
    EXPECT_EQ(modified, server_.stats_store_.counter("listener_manager.listener_modified").value());
    EXPECT_EQ(removed, server_.stats_store_.counter("listener_manager.listener_removed").value());
    EXPECT_EQ(warming, server_.stats_store_
                           .gauge("listener_manager.total_listeners_warming",
                                  Stats::Gauge::ImportMode::NeverImport)
                           .value());
    EXPECT_EQ(active, server_.stats_store_
                          .gauge("listener_manager.total_listeners_active",
                                 Stats::Gauge::ImportMode::NeverImport)
                          .value());
    EXPECT_EQ(draining, server_.stats_store_
                            .gauge("listener_manager.total_listeners_draining",
                                   Stats::Gauge::ImportMode::NeverImport)
                            .value());
    EXPECT_EQ(draining_filter_chains, server_.stats_store_
                                          .gauge("listener_manager.total_filter_chains_draining",
                                                 Stats::Gauge::ImportMode::NeverImport)
                                          .value());
  }

  void checkConfigDump(
      const std::string& expected_dump_yaml,
      const Matchers::StringMatcher& name_matcher = Matchers::UniversalStringMatcher()) {
    auto message_ptr =
        server_.admin_.config_tracker_.config_tracker_callbacks_["listeners"](name_matcher);
    const auto& listeners_config_dump =
        Envoy::Protobuf::DynamicCastMessage<envoy::admin::v3::ListenersConfigDump>(*message_ptr);
    envoy::admin::v3::ListenersConfigDump expected_listeners_config_dump;
    TestUtility::loadFromYaml(expected_dump_yaml, expected_listeners_config_dump);
    EXPECT_EQ(expected_listeners_config_dump.DebugString(), listeners_config_dump.DebugString());
  }

  bool addOrUpdateListener(const envoy::config::listener::v3::Listener& config,
                           const std::string& version_info = "", bool added_via_api = true) {
    // Automatically inject a matcher that always matches "foo" if not present.
    envoy::config::listener::v3::Listener listener;
    listener.MergeFrom(config);
    if (use_matcher_ && !listener.has_filter_chain_matcher()) {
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
        on_no_match:
          action:
            name: foo
            typed_config:
              "@type": type.googleapis.com/google.protobuf.StringValue
              value: foo
      )EOF";
      TestUtility::loadFromYaml(filter_chain_matcher, *listener.mutable_filter_chain_matcher());
    }
    auto status_or_error = manager_->addOrUpdateListener(listener, version_info, added_via_api);
    if (status_or_error.status().ok()) {
      return status_or_error.value();
    }
    throw EnvoyException(std::string(status_or_error.status().message()));
  }

  void testListenerUpdateWithSocketOptionsChange(const std::string& origin,
                                                 const std::string& updated,
                                                 bool multiple_addresses = false) {
    InSequence s;

    EXPECT_CALL(*worker_, start(_, _, _));
    ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

    auto socket = std::make_shared<testing::NiceMock<Network::MockListenSocket>>();
    setSocketFlag(*socket, SOL_SOCKET, SO_REUSEPORT,
                  default_bind_type == ListenerComponentFactory::BindType::ReusePort);

    ListenerHandle* listener_origin = expectListenerCreate(true, true);
    if (multiple_addresses) {
      EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0))
          .Times(2)
          .WillRepeatedly(Return(socket));
    } else {
      EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0))
          .WillOnce(Return(socket));
    }
    EXPECT_CALL(listener_origin->target_, initialize());
    EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(origin)));
    checkStats(__LINE__, 1, 0, 0, 1, 0, 0, 0);
    EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
    listener_origin->target_.ready();
    worker_->callAddCompletion();
    EXPECT_EQ(1UL, manager_->listeners().size());
    checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

    ListenerHandle* listener_updated = expectListenerCreate(true, true);
    if (multiple_addresses) {
      EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0))
          .Times(2)
          .WillRepeatedly(Return(socket));
    } else {
      EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0))
          .WillOnce(Return(socket));
    }
    EXPECT_CALL(listener_updated->target_, initialize());
    EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(updated)));

    // Should be both active and warming now.
    EXPECT_EQ(1UL, manager_->listeners(ListenerManager::WARMING).size());
    EXPECT_EQ(1UL, manager_->listeners(ListenerManager::ACTIVE).size());
    checkStats(__LINE__, 1, 1, 0, 1, 1, 0, 0);

    EXPECT_CALL(*listener_updated, onDestroy());
    EXPECT_CALL(*listener_origin, onDestroy());
  }

  void testListenerUpdateWithSocketOptionsChangeRejected(const std::string& origin,
                                                         const std::string& updated,
                                                         const std::string& message) {
    InSequence s;

    EXPECT_CALL(*worker_, start(_, _, _));
    ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

    auto socket = std::make_shared<testing::NiceMock<Network::MockListenSocket>>();

    ListenerHandle* listener_origin = expectListenerCreate(true, true);
    EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, default_bind_type, _, 0))
        .WillOnce(Return(socket));
    EXPECT_CALL(listener_origin->target_, initialize());
    EXPECT_TRUE(addOrUpdateListener(parseListenerFromV3Yaml(origin)));
    checkStats(__LINE__, 1, 0, 0, 1, 0, 0, 0);
    EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
    listener_origin->target_.ready();
    worker_->callAddCompletion();
    EXPECT_EQ(1UL, manager_->listeners().size());
    checkStats(__LINE__, 1, 0, 0, 0, 1, 0, 0);

    ListenerHandle* listener_updated = expectListenerCreate(true, true);
    EXPECT_CALL(*listener_updated, onDestroy());
    EXPECT_THROW_WITH_MESSAGE(addOrUpdateListener(parseListenerFromV3Yaml(updated)), EnvoyException,
                              message);

    EXPECT_CALL(*listener_origin, onDestroy());
  }

  // Makes the socket report a flag option it set.
  static void setSocketFlag(Network::MockListenSocket& socket, int level, int optname, bool value) {
    ON_CALL(*socket.io_handle_, getOption(level, optname, _, _))
        .WillByDefault([value](int, int, void* optval, socklen_t* optlen) {
          *static_cast<int*>(optval) = value ? 1 : 0;
          *optlen = sizeof(int);
          return Api::SysCallIntResult{0, 0};
        });
  }

  // Makes the socket report the IPV6_V6ONLY mode it bound with and whether it set SO_REUSEPORT.
  static void setSocketModes(Network::MockListenSocket& socket, bool v6only, bool reuse_port) {
    setSocketFlag(socket, IPPROTO_IPV6, IPV6_V6ONLY, v6only);
    setSocketFlag(socket, SOL_SOCKET, SO_REUSEPORT, reuse_port);
  }

  // Adds a listener on `::`, removes it while the workers keep its sockets open, and adds it back
  // with ipv4_compat. Only with reuse port on both listeners and on the draining socket does the
  // new listener open new sockets.
  void testAddDrainingListenerWithIpv4CompatChange(bool reuse_port, bool socket_reuses_port) {
    constexpr absl::string_view listener_yaml = R"EOF(
name: foo
address:
  socket_address:
    address: "::"
    port_value: 1234
    ipv4_compat: {}
enable_reuse_port: {}
filter_chains:
- filters: []
  )EOF";
    const ListenerComponentFactory::BindType bind_type =
        reuse_port ? ListenerComponentFactory::BindType::ReusePort
                   : ListenerComponentFactory::BindType::NoReusePort;
    InSequence s;

    EXPECT_CALL(*worker_, start(_, _, _));
    ASSERT_OK(manager_->startWorkers(guard_dog_, callback_.AsStdFunction()));

    // A new socket binds beside the draining one only when both set SO_REUSEPORT.
    const bool opens_new_sockets = reuse_port && socket_reuses_port;
    setSocketModes(*listener_factory_.socket_, /*v6only=*/true, socket_reuses_port);
    ListenerHandle* listener_foo = expectListenerCreate(false, true);
    EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, bind_type, _, 0));
    EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
    EXPECT_TRUE(addOrUpdateListener(
        parseListenerFromV3Yaml(fmt::format(listener_yaml, false, reuse_port))));
    worker_->callAddCompletion();

    std::function<void()> stop_completion;
    EXPECT_CALL(*worker_, stopListener(_, _, _))
        .WillOnce([&stop_completion](Network::ListenerConfig&,
                                     const Network::ExtraShutdownListenerOptions&,
                                     std::function<void()> completion) -> void {
          stop_completion = std::move(completion);
        });
    EXPECT_CALL(*listener_foo->drain_manager_, startDrainSequence(Network::DrainDirection::All, _));
    EXPECT_TRUE(manager_->removeListener("foo"));
    EXPECT_CALL(*worker_, removeListener(_, _));
    listener_foo->drain_manager_->drain_sequence_completion_();

    ListenerHandle* listener_foo2 = expectListenerCreate(false, true);
    if (opens_new_sockets) {
      EXPECT_CALL(listener_factory_, createListenSocket(_, _, _, bind_type, _, 0));
    } else {
      EXPECT_CALL(*listener_factory_.socket_, duplicate());
    }
    EXPECT_CALL(*worker_, addListener(_, _, _, _, _));
    const std::string warning = "listener 'foo' keeps the socket for address [::]:1234, whose "
                                "IPV6_V6ONLY mode differs from the ipv4_compat of the listener";
    const envoy::config::listener::v3::Listener updated =
        parseListenerFromV3Yaml(fmt::format(listener_yaml, true, reuse_port));
    if (opens_new_sockets) {
      EXPECT_TRUE(addOrUpdateListener(updated));
    } else {
      EXPECT_LOG_CONTAINS("warn", warning, EXPECT_TRUE(addOrUpdateListener(updated)));
    }
    worker_->callAddCompletion();

    stop_completion();
    EXPECT_CALL(*listener_foo, onDestroy());
    worker_->callRemovalCompletion();
    EXPECT_CALL(*listener_foo2, onDestroy());
  }

  NiceMock<Api::MockOsSysCalls> os_sys_calls_;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls_{&os_sys_calls_};
  Api::OsSysCallsImpl os_sys_calls_actual_;
  NiceMock<MockInstance> server_;
  class DumbInternalListenerRegistry : public Singleton::Instance,
                                       public Network::InternalListenerRegistry {
  public:
    MOCK_METHOD(Network::LocalInternalListenerRegistry*, getLocalRegistry, ());
  };
  std::shared_ptr<DumbInternalListenerRegistry> internal_registry_{
      std::make_shared<DumbInternalListenerRegistry>()};

  std::unique_ptr<NiceMock<MockListenerComponentFactory>> listener_factory_ptr_;
  NiceMock<MockListenerComponentFactory>& listener_factory_;
  NiceMock<ProtobufMessage::MockValidationVisitor> validation_visitor;
  MockWorker* worker_ = new MockWorker();
  NiceMock<MockWorkerFactory> worker_factory_;
  std::unique_ptr<ListenerManagerImpl> manager_;
  NiceMock<MockGuardDog> guard_dog_;
  Event::SimulatedTimeSystem time_system_;
  Api::ApiPtr api_;
  Network::Address::InstanceConstSharedPtr local_address_;
  Network::Address::InstanceConstSharedPtr remote_address_;
  Network::Address::InstanceConstSharedPtr direct_remote_address_;
  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
  std::unique_ptr<Network::MockConnectionSocket> socket_;
  uint64_t listener_tag_{1};
  bool enable_dispatcher_stats_{false};
  NiceMock<testing::MockFunction<void()>> callback_;
  // Test parameter indicating whether the unified filter chain matcher is enabled.
  bool use_matcher_;
  TestScopedRuntime scoped_runtime_;
  std::shared_ptr<Filter::NetworkFilterConfigProviderManagerImpl> network_config_provider_manager_;
  std::shared_ptr<Filter::TcpListenerFilterConfigProviderManagerImpl>
      tcp_listener_config_provider_manager_;
  std::shared_ptr<Filter::QuicListenerFilterConfigProviderManagerImpl>
      quic_listener_config_provider_manager_;
};
} // namespace Server
} // namespace Envoy
