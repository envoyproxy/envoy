#include <functional>

#include "envoy/extensions/access_loggers/file/v3/file.pb.h"
#include "envoy/extensions/filters/network/dynamic_modules/v3/dynamic_modules.pb.h"

#include "test/integration/base_overload_integration_test.h"
#include "test/integration/integration.h"
#include "test/test_common/environment.h"
#include "test/test_common/utility.h"

namespace Envoy {

using DynamicModuleNetworkFilterProto =
    envoy::extensions::filters::network::dynamic_modules::v3::DynamicModuleNetworkFilter;
using DynamicModuleConfigModifier = std::function<void(DynamicModuleNetworkFilterProto&)>;

class DynamicModulesNetworkIntegrationTestBase : public BaseIntegrationTest {
public:
  explicit DynamicModulesNetworkIntegrationTestBase(Network::Address::IpVersion version)
      : BaseIntegrationTest(version, ConfigHelper::tcpProxyConfig()) {
    skip_tag_extraction_rule_check_ = true;
    enableHalfClose(true);
  }

protected:
  void initializeFilter(const std::string& filter_name, const std::string& module_name,
                        const std::string& search_path, const std::string& config = "",
                        DynamicModuleConfigModifier modify_config = nullptr) {
    TestEnvironment::setEnvVar("ENVOY_DYNAMIC_MODULES_SEARCH_PATH",
                               TestEnvironment::substitute(search_path), 1);

    DynamicModuleNetworkFilterProto dm_config;
    dm_config.mutable_dynamic_module_config()->set_name(module_name);
    dm_config.set_filter_name(filter_name);
    if (!config.empty()) {
      Protobuf::StringValue filter_config;
      filter_config.set_value(config);
      std::ignore = dm_config.mutable_filter_config()->PackFrom(filter_config);
    }
    if (modify_config != nullptr) {
      modify_config(dm_config);
    }

    config_helper_.addConfigModifier(
        [dm_config](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
          auto* filter_chain = listener->mutable_filter_chains(0);

          // Get the existing tcp_proxy filter.
          auto tcp_proxy_filter = filter_chain->filters(0);

          // Clear and rebuild with dynamic modules first, then tcp_proxy.
          filter_chain->clear_filters();

          // Add the dynamic module filter.
          addDynamicModuleFilter(*filter_chain, dm_config);

          // Add the tcp_proxy back.
          filter_chain->add_filters()->CopyFrom(tcp_proxy_filter);
        });

    BaseIntegrationTest::initialize();
  }

  static void addDynamicModuleFilter(envoy::config::listener::v3::FilterChain& filter_chain,
                                     const DynamicModuleNetworkFilterProto& dm_config) {
    auto* dm_filter = filter_chain.add_filters();
    dm_filter->set_name("envoy.filters.network.dynamic_modules");
    std::ignore = dm_filter->mutable_typed_config()->PackFrom(dm_config);
  }

  static void addFileAccessLog(DynamicModuleNetworkFilterProto& dm_config, const std::string& path,
                               const std::string& format) {
    envoy::extensions::access_loggers::file::v3::FileAccessLog file_access_log;
    file_access_log.set_path(path);
    file_access_log.mutable_log_format()->mutable_text_format_source()->set_inline_string(
        absl::StrCat(format, "\n"));
    auto* access_log = dm_config.add_access_log();
    access_log->set_name("envoy.access_loggers.file");
    std::ignore = access_log->mutable_typed_config()->PackFrom(file_access_log);
  }
};

class DynamicModulesNetworkIntegrationTest
    : public testing::TestWithParam<Network::Address::IpVersion>,
      public DynamicModulesNetworkIntegrationTestBase {
public:
  DynamicModulesNetworkIntegrationTest() : DynamicModulesNetworkIntegrationTestBase(GetParam()) {}

  void initializeCFilter(const std::string& filter_name, const std::string& config = "",
                         DynamicModuleConfigModifier modify_config = nullptr) {
    initializeFilter(filter_name, "network_no_op",
                     "{{ test_rundir }}/test/extensions/dynamic_modules/test_data/c", config,
                     std::move(modify_config));
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, DynamicModulesNetworkIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// The timer API is only in the Rust SDK, so this runs the Rust test module directly. The filter
// creates a timer on the connection's worker, re-arms it from the fired hook twice and then drops
// it from inside the hook on the third fire.
TEST_P(DynamicModulesNetworkIntegrationTest, FilterTimerFiresOnWorker) {
  initializeFilter("timer", "network_integration_test",
                   "{{ test_rundir }}/test/extensions/dynamic_modules/test_data/rust");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->connected());
  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));

  test_server_->waitForCounter("dynamicmodulescustom.timer_fired_total", testing::Eq(3));

  ASSERT_TRUE(tcp_client->write("", true));
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());
  ASSERT_TRUE(fake_upstream_connection->close());
  tcp_client->waitForHalfClose();
  tcp_client->close();
  // The timer is not re-armed after the third fire.
  EXPECT_EQ(3, test_server_->counter("dynamicmodulescustom.timer_fired_total")->value());
}

// The config timer runs on the main thread. The filter config creates it and re-arms it from every
// fire. On the third fire, the hook re-arms it for 10ms and then drops it, so it is armed when it
// is deleted, and arms a second timer for 100ms. The hook records each timer's fires in its own
// gauge through the config handle it receives.
TEST_P(DynamicModulesNetworkIntegrationTest, ConfigTimerFiresOnMainThread) {
  initializeFilter("config_timer", "network_integration_test",
                   "{{ test_rundir }}/test/extensions/dynamic_modules/test_data/rust");

  test_server_->waitForGauge("dynamicmodulescustom.config_timer_second_fires", testing::Eq(1));
  // Had the deleted timer survived, it would have fired again before the second timer.
  EXPECT_EQ(3, test_server_->gauge("dynamicmodulescustom.config_timer_fires")->value());
}

// The filter takes each read slice from Envoy and owns it, upper-cases its bytes in place and keeps
// the slices until end of stream. It then returns the bytes to the read buffer and frees the slices
// on another thread, so the upstream gets the whole stream upper-cased, once, with the end of
// stream.
TEST_P(DynamicModulesNetworkIntegrationTest, OwnedReadBufferSlices) {
  initializeFilter("owned_slices", "network_integration_test",
                   "{{ test_rundir }}/test/extensions/dynamic_modules/test_data/rust");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->connected());
  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));

  ASSERT_TRUE(tcp_client->write("hello ", false));
  // The first read is taken and kept, so it reaches the filter before the second write.
  test_server_->waitForCounter("dynamicmodulescustom.owned_bytes_taken", testing::Eq(6));
  ASSERT_TRUE(tcp_client->write("world", true));

  std::string data;
  ASSERT_TRUE(fake_upstream_connection->waitForData(11, &data));
  EXPECT_EQ("HELLO WORLD", data);
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());
  EXPECT_EQ(11, test_server_->counter("dynamicmodulescustom.owned_bytes_taken")->value());
  EXPECT_LE(2, test_server_->counter("dynamicmodulescustom.owned_slices_taken")->value());

  ASSERT_TRUE(fake_upstream_connection->close());
  tcp_client->waitForHalfClose();
  tcp_client->close();
}

// The drain API is only in the Rust SDK. The filter counts the drain started event and closes the
// connection at the next read once should_drain_close says so. Under the immediate strategy that
// is the first read after the drain, both for a connection open when the drain starts and for one
// accepted after it, which the listener notifies as it accepts it.
TEST_P(DynamicModulesNetworkIntegrationTest, DrainStartedAndShouldDrainClose) {
  drain_strategy_ = Server::DrainStrategy::Immediate;
  drain_time_ = std::chrono::seconds(100);
  initializeFilter("drain_close", "network_integration_test",
                   "{{ test_rundir }}/test/extensions/dynamic_modules/test_data/rust");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->connected());
  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));
  // Before the drain the filter passes reads on.
  ASSERT_TRUE(tcp_client->write("hello", false));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));
  EXPECT_EQ(0, test_server_->counter("dynamicmodulescustom.drain_started_total")->value());

  startServerDrain();
  test_server_->waitForCounter("dynamicmodulescustom.drain_started_total", testing::Eq(1));
  ASSERT_TRUE(tcp_client->write("world", false));
  // Both peers enable half close, so the filter's close reaches each of them as a half close.
  tcp_client->waitForHalfClose();
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());
  ASSERT_TRUE(fake_upstream_connection->close());
  tcp_client->close();
  EXPECT_EQ(1, test_server_->counter("dynamicmodulescustom.drain_close_total")->value());

  IntegrationTcpClientPtr late_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(late_client->connected());
  FakeRawConnectionPtr late_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(late_upstream_connection));
  test_server_->waitForCounter("dynamicmodulescustom.drain_started_total", testing::Eq(2));
  ASSERT_TRUE(late_client->write("hello", false));
  late_client->waitForHalfClose();
  ASSERT_TRUE(late_upstream_connection->waitForHalfClose());
  ASSERT_TRUE(late_upstream_connection->close());
  late_client->close();
  EXPECT_EQ(2, test_server_->counter("dynamicmodulescustom.drain_close_total")->value());
}

// With the connection drain runtime feature off, no drain started event arrives, since the drain
// manager can turn true only after it, and should_drain_close follows the drain manager, which the
// drain sequence started.
TEST_P(DynamicModulesNetworkIntegrationTest, ShouldDrainCloseWithTheRuntimeFeatureOff) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.use_connection_event_drain",
                                    "false");
  drain_strategy_ = Server::DrainStrategy::Immediate;
  drain_time_ = std::chrono::seconds(100);
  initializeFilter("drain_close", "network_integration_test",
                   "{{ test_rundir }}/test/extensions/dynamic_modules/test_data/rust");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->connected());
  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));
  ASSERT_TRUE(tcp_client->write("hello", false));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));

  startServerDrain();
  ASSERT_TRUE(tcp_client->write("world", false));
  tcp_client->waitForHalfClose();
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());
  ASSERT_TRUE(fake_upstream_connection->close());
  tcp_client->close();
  EXPECT_EQ(1, test_server_->counter("dynamicmodulescustom.drain_close_total")->value());
  EXPECT_EQ(0, test_server_->counter("dynamicmodulescustom.drain_started_total")->value());
}

// Under the gradual strategy an idle connection reads nothing that could close it, so the filter
// arms a timer for the proactive drain delay from the drain started event and closes it when the
// timer fires. With a 3 second drain time and the filter's 500 ms grace period, the delay ends in
// the window from 2000 to 2500 ms after the drain started, so the connection closes before the
// drain ends. The random value is pinned to the top of the 500 ms span, so the delay is 2499 ms
// less the time between the start of the drain and the event. The test checks only that the delay
// is set and at most 2499 ms, since that time varies, and the unit tests pin the exact window.
TEST_P(DynamicModulesNetworkIntegrationTest, ProactiveDrainClosesAnIdleConnection) {
  drain_strategy_ = Server::DrainStrategy::Gradual;
  drain_time_ = std::chrono::seconds(3);
  setDeterministicValue(499);
  initializeFilter("drain_close", "network_integration_test",
                   "{{ test_rundir }}/test/extensions/dynamic_modules/test_data/rust");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->connected());
  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));

  startServerDrain();
  test_server_->waitForCounter("dynamicmodulescustom.drain_started_total", testing::Eq(1));
  tcp_client->waitForHalfClose();
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());
  ASSERT_TRUE(fake_upstream_connection->close());
  tcp_client->close();
  EXPECT_EQ(1, test_server_->counter("dynamicmodulescustom.proactive_drain_close_total")->value());
  EXPECT_EQ(0, test_server_->counter("dynamicmodulescustom.drain_close_total")->value());
  const uint64_t delay_ms =
      test_server_->gauge("dynamicmodulescustom.proactive_drain_delay_ms")->value();
  EXPECT_GT(delay_ms, 0);
  EXPECT_LE(delay_ms, 2499);
}

TEST_P(DynamicModulesNetworkIntegrationTest, PassThrough) {
  initializeCFilter("passthrough");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->connected());

  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));

  // Send data from client to upstream.
  ASSERT_TRUE(tcp_client->write("hello", false));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));

  // Send data from upstream to client.
  ASSERT_TRUE(fake_upstream_connection->write("world"));
  tcp_client->waitForData("world");

  // Half-close to properly close the connection.
  ASSERT_TRUE(tcp_client->write("", true));
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());
  ASSERT_TRUE(fake_upstream_connection->close());
  tcp_client->waitForHalfClose();
  tcp_client->close();
}

TEST_P(DynamicModulesNetworkIntegrationTest, LargeData) {
  initializeCFilter("passthrough");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->connected());

  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));

  // Send large data from client to upstream with half-close.
  std::string large_data(100000, 'x');
  ASSERT_TRUE(tcp_client->write(large_data, true));
  ASSERT_TRUE(fake_upstream_connection->waitForData(100000));
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());

  // Close from upstream.
  ASSERT_TRUE(fake_upstream_connection->close());
  tcp_client->waitForHalfClose();
  tcp_client->close();
}

TEST_P(DynamicModulesNetworkIntegrationTest, HalfClose) {
  initializeCFilter("passthrough");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->connected());

  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));

  // Send data and half-close from client.
  ASSERT_TRUE(tcp_client->write("hello", true));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());

  // Send data and close from upstream.
  ASSERT_TRUE(fake_upstream_connection->write("world", true));
  tcp_client->waitForData("world");
  tcp_client->waitForHalfClose();
  tcp_client->close();
}

// The filter logs the bytes that the TCP proxy behind it counts.
TEST_P(DynamicModulesNetworkIntegrationTest, AccessLogBeforeTcpProxy) {
  const std::string access_log_path = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  initializeCFilter("passthrough", "",
                    [access_log_path](DynamicModuleNetworkFilterProto& dm_config) {
                      addFileAccessLog(dm_config, access_log_path,
                                       "%ACCESS_LOG_TYPE% %DOWNSTREAM_WIRE_BYTES_RECEIVED% "
                                       "%DOWNSTREAM_WIRE_BYTES_SENT% %UPSTREAM_WIRE_BYTES_SENT% "
                                       "%UPSTREAM_WIRE_BYTES_RECEIVED%");
                    });

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));
  ASSERT_TRUE(tcp_client->write("hello", true));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());
  ASSERT_TRUE(fake_upstream_connection->write("world!", true));
  ASSERT_TRUE(tcp_client->waitForData(6));
  EXPECT_EQ("world!", tcp_client->data());
  tcp_client->waitForHalfClose();
  tcp_client->close();

  EXPECT_EQ("TcpConnectionEnd 5 6 5 6", waitForAccessLog(access_log_path));
}

// The filter logs the connection even when an earlier filter stops the chain before it.
TEST_P(DynamicModulesNetworkIntegrationTest, AccessLogWhenEarlierFilterStopsIteration) {
  const std::string access_log_path = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  TestEnvironment::setEnvVar(
      "ENVOY_DYNAMIC_MODULES_SEARCH_PATH",
      TestEnvironment::substitute("{{ test_rundir }}/test/extensions/dynamic_modules/test_data/c"),
      1);
  config_helper_.addConfigModifier(
      [access_log_path](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
        auto* filter_chain =
            bootstrap.mutable_static_resources()->mutable_listeners(0)->mutable_filter_chains(0);
        filter_chain->clear_filters();
        DynamicModuleNetworkFilterProto stopping_config;
        stopping_config.mutable_dynamic_module_config()->set_name("network_stop_iteration");
        addDynamicModuleFilter(*filter_chain, stopping_config);
        DynamicModuleNetworkFilterProto logging_config;
        logging_config.mutable_dynamic_module_config()->set_name("network_no_op");
        logging_config.set_terminal_filter(true);
        addFileAccessLog(logging_config, access_log_path, "%ACCESS_LOG_TYPE% %STREAM_ID%");
        addDynamicModuleFilter(*filter_chain, logging_config);
      });
  BaseIntegrationTest::initialize();

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->connected());
  tcp_client->close();

  // The filter never saw the new connection, so it gave the connection no stream ID.
  EXPECT_EQ("TcpConnectionEnd -", waitForAccessLog(access_log_path));
}

// The filter flushes periodic logs while the connection is open, and the log of its end comes last.
TEST_P(DynamicModulesNetworkIntegrationTest, PeriodicAccessLog) {
  const std::string access_log_path = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  initializeCFilter(
      "passthrough", "", [access_log_path](DynamicModuleNetworkFilterProto& dm_config) {
        addFileAccessLog(dm_config, access_log_path, "%ACCESS_LOG_TYPE%");
        dm_config.mutable_access_log_options()->mutable_access_log_flush_interval()->set_nanos(
            100000000);
      });

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));
  EXPECT_EQ("TcpPeriodic", waitForAccessLog(access_log_path, 0, /*allow_excess_entries=*/true));

  ASSERT_TRUE(tcp_client->write("", true));
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());
  ASSERT_TRUE(fake_upstream_connection->close());
  tcp_client->waitForHalfClose();
  tcp_client->close();
  test_server_.reset();

  const std::vector<std::string> entries = waitForAccessLogEntries(access_log_path, nullptr, 2);
  EXPECT_EQ("TcpConnectionEnd", entries.back());
  EXPECT_THAT(std::vector<std::string>(entries.begin(), entries.end() - 1),
              testing::Each("TcpPeriodic"));
}

class DynamicModulesNetworkSdkIntegrationTest : public testing::TestWithParam<std::string>,
                                                public DynamicModulesNetworkIntegrationTestBase {
public:
  DynamicModulesNetworkSdkIntegrationTest()
      : DynamicModulesNetworkIntegrationTestBase(GetParam() == "rust"
                                                     ? Envoy::Network::Address::IpVersion::v4
                                                     : Envoy::Network::Address::IpVersion::v6) {}

  void initializeSdkFilter(const std::string& filter_name, const std::string& config = "") {
    initializeFilter(filter_name, "network_integration_test",
                     "{{ test_rundir }}/test/extensions/dynamic_modules/test_data/" + GetParam(),
                     config);
  }
};

#ifndef __SANITIZE_ADDRESS__
auto DynamicModulesNetworkSdkIntegrationTestValues = testing::Values("rust", "go", "cpp");
#else
auto DynamicModulesNetworkSdkIntegrationTestValues = testing::Values("rust", "go");
#endif

INSTANTIATE_TEST_SUITE_P(SdkLanguages, DynamicModulesNetworkSdkIntegrationTest,
                         DynamicModulesNetworkSdkIntegrationTestValues,
                         [](const testing::TestParamInfo<std::string>& info) {
                           return info.param;
                         });

TEST_P(DynamicModulesNetworkSdkIntegrationTest, FlowControl) {
  initializeSdkFilter("flow_control");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->connected());

  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));

  // Send data from client to upstream.
  ASSERT_TRUE(tcp_client->write("hello", false));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));

  // Send data from upstream to client.
  ASSERT_TRUE(fake_upstream_connection->write("world"));
  tcp_client->waitForData("world");

  // Half-close to properly close the connection.
  ASSERT_TRUE(tcp_client->write("", true));
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());
  ASSERT_TRUE(fake_upstream_connection->close());
  tcp_client->waitForHalfClose();
  tcp_client->close();
}

TEST_P(DynamicModulesNetworkSdkIntegrationTest, ConnectionState) {
  initializeSdkFilter("connection_state");

  // The config factory emits a counter directly from the config context, exercising config-scoped
  // metric emission. Only the Rust and Go SDKs expose config-handle metrics; the C++ SDK does not.
  if (GetParam() != "cpp") {
    test_server_->waitForCounter("dynamicmodulescustom.config_total", testing::Ge(1));
  }

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->connected());

  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));

  // Send data from client to upstream.
  ASSERT_TRUE(tcp_client->write("hello", false));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));

  // Send data from upstream to client.
  ASSERT_TRUE(fake_upstream_connection->write("world"));
  tcp_client->waitForData("world");

  // Half-close to properly close the connection.
  ASSERT_TRUE(tcp_client->write("", true));
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());
  ASSERT_TRUE(fake_upstream_connection->close());
  tcp_client->waitForHalfClose();
  tcp_client->close();
}

TEST_P(DynamicModulesNetworkSdkIntegrationTest, HalfCloseControl) {
  initializeSdkFilter("half_close");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->connected());

  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));

  // Send data and half-close from client.
  ASSERT_TRUE(tcp_client->write("hello", true));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());

  // Send data and close from upstream.
  ASSERT_TRUE(fake_upstream_connection->write("world", true));
  tcp_client->waitForData("world");
  tcp_client->waitForHalfClose();
  tcp_client->close();
}

TEST_P(DynamicModulesNetworkSdkIntegrationTest, BufferLimits) {
  initializeSdkFilter("buffer_limits");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->connected());

  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));

  // Send data from client to upstream.
  ASSERT_TRUE(tcp_client->write("hello", false));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));

  // Send data from upstream to client.
  ASSERT_TRUE(fake_upstream_connection->write("world"));
  tcp_client->waitForData("world");

  // Half-close to properly close the connection.
  ASSERT_TRUE(tcp_client->write("", true));
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());
  ASSERT_TRUE(fake_upstream_connection->close());
  tcp_client->waitForHalfClose();
  tcp_client->close();
}

// The filter enables the write buffer drained event on new connection and counts each event that
// finds the write buffer empty. Each write from the upstream reaches the client through the
// downstream connection's write buffer, and the write that empties it raises the event.
TEST_P(DynamicModulesNetworkSdkIntegrationTest, WriteBufferDrained) {
  initializeSdkFilter("write_buffer_drained");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->connected());

  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));

  ASSERT_TRUE(fake_upstream_connection->write("world"));
  tcp_client->waitForData("world");
  test_server_->waitForCounter("dynamicmodulescustom.write_buffer_drained_total", testing::Ge(1));

  // A later write that empties the buffer raises it again.
  ASSERT_TRUE(fake_upstream_connection->write("again"));
  tcp_client->waitForData("worldagain");
  test_server_->waitForCounter("dynamicmodulescustom.write_buffer_drained_total", testing::Ge(2));

  ASSERT_TRUE(tcp_client->write("", true));
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());
  ASSERT_TRUE(fake_upstream_connection->close());
  tcp_client->waitForHalfClose();
  tcp_client->close();
}

TEST_P(DynamicModulesNetworkSdkIntegrationTest, DynamicMetadata) {
  initializeSdkFilter("dynamic_metadata");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->connected());

  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));

  // The filter sets dynamic metadata and reads the untyped values back on new connection, checking
  // them in the module. A failure there stops the chain and the upstream never sees data.
  ASSERT_TRUE(tcp_client->write("hello", false));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));

  ASSERT_TRUE(tcp_client->write("", true));
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());
  ASSERT_TRUE(fake_upstream_connection->close());
  tcp_client->waitForHalfClose();
  tcp_client->close();
}

TEST_P(DynamicModulesNetworkSdkIntegrationTest, UpstreamConnectionId) {
  if (GetParam() != "rust") {
    GTEST_SKIP() << "the upstream_connection_id filter is only in the rust test module";
  }

  initializeSdkFilter("upstream_connection_id");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->connected());

  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));

  ASSERT_TRUE(tcp_client->write("hello", false));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));

  ASSERT_TRUE(fake_upstream_connection->write("world"));
  tcp_client->waitForData("world");

  ASSERT_TRUE(tcp_client->write("", true));
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());
  ASSERT_TRUE(fake_upstream_connection->close());
  tcp_client->waitForHalfClose();
  tcp_client->close();
}

TEST_P(DynamicModulesNetworkSdkIntegrationTest, ReadAttributes) {
  if (GetParam() != "rust") {
    GTEST_SKIP() << "the read_attributes filter is only in the rust test module";
  }

  initializeSdkFilter("read_attributes");

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->connected());

  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));

  // The filter reads source address and connection id on new connection and asserts in the module.
  // A failure there stops the chain and the upstream never sees data.
  ASSERT_TRUE(tcp_client->write("hello", false));
  ASSERT_TRUE(fake_upstream_connection->waitForData(5));

  ASSERT_TRUE(tcp_client->write("", true));
  ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());
  ASSERT_TRUE(fake_upstream_connection->close());
  tcp_client->waitForHalfClose();
  tcp_client->close();
}

// A terminal module reports the upstream that it reached itself, and the access logs show the
// report as they do for the TCP proxy.
TEST_P(DynamicModulesNetworkSdkIntegrationTest, AccessLogReadsReportedStreamInfo) {
  if (GetParam() != "rust") {
    GTEST_SKIP() << "the access_log_reporter filter is only in the rust test module";
  }

  const std::string types_path = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  const std::string report_path = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  TestEnvironment::setEnvVar(
      "ENVOY_DYNAMIC_MODULES_SEARCH_PATH",
      TestEnvironment::substitute(
          "{{ test_rundir }}/test/extensions/dynamic_modules/test_data/rust"),
      1);
  config_helper_.addConfigModifier(
      [types_path, report_path](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
        auto* filter_chain =
            bootstrap.mutable_static_resources()->mutable_listeners(0)->mutable_filter_chains(0);
        filter_chain->clear_filters();
        DynamicModuleNetworkFilterProto dm_config;
        dm_config.mutable_dynamic_module_config()->set_name("network_integration_test");
        dm_config.set_filter_name("access_log_reporter");
        dm_config.set_terminal_filter(true);
        dm_config.mutable_access_log_options()->set_flush_access_log_on_start(true);
        addFileAccessLog(dm_config, types_path, "%ACCESS_LOG_TYPE%");
        addFileAccessLog(
            dm_config, report_path,
            "%UPSTREAM_HOST% %UPSTREAM_REMOTE_ADDRESS% %UPSTREAM_LOCAL_ADDRESS% %UPSTREAM_CLUSTER% "
            "%UPSTREAM_HOSTS_ATTEMPTED% %UPSTREAM_REQUEST_ATTEMPT_COUNT% "
            "%UPSTREAM_TRANSPORT_FAILURE_REASON% %UPSTREAM_LOCAL_CLOSE_REASON% "
            "%UPSTREAM_DETECTED_CLOSE_TYPE% %RESPONSE_FLAGS% %CUSTOM_FLAGS% "
            "%DOWNSTREAM_WIRE_BYTES_RECEIVED% %DOWNSTREAM_WIRE_BYTES_SENT% "
            "%UPSTREAM_WIRE_BYTES_SENT% %UPSTREAM_WIRE_BYTES_RECEIVED% "
            "%COMMON_DURATION(US_CX_BEG:US_RX_END:us)% %COMMON_DURATION(DS_CX_BEG:DS_CX_END:us)% "
            "%STREAM_ID%");
        addDynamicModuleFilter(*filter_chain, dm_config);
      });
  BaseIntegrationTest::initialize();

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  ASSERT_TRUE(tcp_client->write("hello"));
  ASSERT_TRUE(tcp_client->waitForData(10));
  EXPECT_EQ("hellohello", tcp_client->data());
  tcp_client->close();

  EXPECT_EQ("TcpConnectionStart", waitForAccessLog(types_path, 0, /*allow_excess_entries=*/true));
  EXPECT_EQ("TcpPeriodic", waitForAccessLog(types_path, 1, /*allow_excess_entries=*/true));
  EXPECT_EQ("TcpUpstreamConnected", waitForAccessLog(types_path, 2, /*allow_excess_entries=*/true));
  EXPECT_EQ("TcpConnectionEnd", waitForAccessLog(types_path, 3));
  // The periodic log comes before the module reports a host.
  EXPECT_THAT(waitForAccessLog(report_path, 1, /*allow_excess_entries=*/true),
              testing::MatchesRegex("- - - cluster_0 .*"));
  EXPECT_THAT(waitForAccessLog(report_path, 3),
              testing::MatchesRegex(
                  "10\\.1\\.2\\.3:5432 10\\.1\\.2\\.3:5432 10\\.1\\.2\\.100:41000 cluster_0 "
                  "10\\.1\\.2\\.2:5432,10\\.1\\.2\\.3:5432 2 connection_refused downstream_closed "
                  "LocalReset DC reporter 5 10 5 10 [0-9]+ [0-9]+ [0-9a-f-]{36}"));
}

class DynamicModulesNetworkLoadShedPointIntegrationTest
    : public BaseOverloadIntegrationTest,
      public DynamicModulesNetworkSdkIntegrationTest {
public:
  // Saturates the trigger of the load shed point that the module checks.
  void initializeOverloadedLoadShedPoint(bool bypass_overload_manager) {
    setupOverloadManagerConfig(
        TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "test.dynamic_module_load_shed_point"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.9
    )EOF"));
    config_helper_.addConfigModifier(
        [this, bypass_overload_manager](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          *bootstrap.mutable_overload_manager() = overload_manager_config_;
          bootstrap.mutable_static_resources()->mutable_listeners(0)->set_bypass_overload_manager(
              bypass_overload_manager);
        });
    initializeSdkFilter("load_shed_point", "test.dynamic_module_load_shed_point");
    updateResource(0.95);
    test_server_->waitForGauge("overload.test.dynamic_module_load_shed_point.scale_percent",
                               testing::Eq(100));
  }

  void expectProxiedConnection() {
    IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
    FakeRawConnectionPtr fake_upstream_connection;
    ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));
    ASSERT_TRUE(tcp_client->write("hello", /*end_stream=*/true));
    ASSERT_TRUE(fake_upstream_connection->waitForData(5));
    ASSERT_TRUE(fake_upstream_connection->waitForHalfClose());
    ASSERT_TRUE(fake_upstream_connection->close());
    tcp_client->waitForHalfClose();
    tcp_client->close();
  }
};

INSTANTIATE_TEST_SUITE_P(SdkLanguages, DynamicModulesNetworkLoadShedPointIntegrationTest,
                         DynamicModulesNetworkSdkIntegrationTestValues,
                         [](const testing::TestParamInfo<std::string>& info) {
                           return info.param;
                         });

TEST_P(DynamicModulesNetworkLoadShedPointIntegrationTest, ShedsLoad) {
  initializeOverloadedLoadShedPoint(/*bypass_overload_manager=*/false);

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  // The client enables half close, so it sees the closed connection as the end of the stream.
  tcp_client->waitForHalfClose();
  tcp_client->close();
  test_server_->waitForCounter("overload.test.dynamic_module_load_shed_point.shed_load_count",
                               testing::Eq(1));

  updateResource(0.8);
  test_server_->waitForGauge("overload.test.dynamic_module_load_shed_point.scale_percent",
                             testing::Eq(0));
  expectProxiedConnection();
}

TEST_P(DynamicModulesNetworkLoadShedPointIntegrationTest,
       ListenerBypassingOverloadManagerDoesNotShedLoad) {
  initializeOverloadedLoadShedPoint(/*bypass_overload_manager=*/true);

  expectProxiedConnection();
  EXPECT_EQ(0, test_server_->counter("overload.test.dynamic_module_load_shed_point.shed_load_count")
                   ->value());
}

} // namespace Envoy
