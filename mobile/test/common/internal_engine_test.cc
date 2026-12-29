#include <sys/resource.h>

#include <atomic>
#include <list>
#include <memory>
#include <optional>
#include <string>

#include "envoy/config/core/v3/extension.pb.h"
#include "envoy/extensions/filters/http/buffer/v3/buffer.pb.h"
#include "envoy/network/dns.h"
#include "envoy/network/dns_resolver.h"

#include "source/common/api/os_sys_calls_impl.h"
#include "source/common/common/assert.h"
#include "source/common/network/utility.h"

#include "test/common/http/common.h"
#include "test/common/integration/test_server.h"
#include "test/common/mocks/common/mocks.h"
#include "test/common/mocks/dns/mock_dns_resolver.pb.h"
#include "test/mocks/thread/mocks.h"
#include "test/test_common/registry.h"
#include "test/test_common/threadsafe_singleton_injector.h"
#include "test/test_common/utility.h"

#include "absl/container/flat_hash_set.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "gtest/gtest.h"
#include "test/cc/engine_builder_test_shim.h"
#include "library/common/api/external.h"
#include "library/common/bridge//utility.h"
#include "library/common/http/header_utility.h"
#include "library/common/internal_engine.h"

namespace Envoy {

using testing::_;
using testing::ByMove;
using testing::Return;

constexpr Logger::Levels LOG_LEVEL = Logger::Levels::debug;
constexpr int kDefaultTimeoutSec = 3 * TIMEOUT_FACTOR;

struct EngineTestContext {
  absl::Notification on_engine_running;
  absl::Notification on_exit;
  absl::Notification on_log;
  absl::Notification on_log_exit;
  absl::Notification on_event;
};

// RAII wrapper for the engine, ensuring that we properly shut down the engine. If the engine
// thread is not torn down, we end up with TSAN failures during shutdown due to a data race
// between the main thread and the engine thread both writing to the
// Envoy::Logger::current_log_context global.
struct TestEngine {
  TestEngine(std::unique_ptr<EngineCallbacks> callbacks, const Logger::Levels log_level) {
    engine_ = std::make_unique<InternalEngine>(std::move(callbacks), /*logger=*/nullptr,
                                               /*event_tracker=*/nullptr);
    Platform::EngineBuilder builder;
    auto bootstrap = builder.generateBootstrap();
    auto options = std::make_shared<Envoy::OptionsImplBase>();
    options->setConfigProto(std::move(bootstrap));
    options->setLogLevel(static_cast<spdlog::level::level_enum>(log_level));
    engine_->run(std::move(options));
  }

  envoy_engine_t handle() const { return reinterpret_cast<envoy_engine_t>(engine_.get()); }

  envoy_status_t terminate() const { return engine_->terminate(); }

  [[nodiscard]] bool isTerminated() const { return engine_->isTerminated(); }

  std::unique_ptr<InternalEngine> engine_;
};

std::unique_ptr<EngineCallbacks> createDefaultEngineCallbacks(EngineTestContext& test_context) {
  std::unique_ptr<EngineCallbacks> engine_callbacks = std::make_unique<EngineCallbacks>();
  engine_callbacks->on_engine_running_ = [&] { test_context.on_engine_running.Notify(); };
  engine_callbacks->on_exit_ = [&] { test_context.on_exit.Notify(); };
  return engine_callbacks;
}

// Transform C map to C++ map.
[[maybe_unused]] static inline std::map<std::string, std::string> toMap(envoy_map map) {
  std::map<std::string, std::string> new_map;
  for (envoy_map_size_t i = 0; i < map.length; i++) {
    envoy_map_entry header = map.entries[i];
    const auto key = Bridge::Utility::copyToString(header.key);
    const auto value = Bridge::Utility::copyToString(header.value);
    new_map.emplace(key, value);
  }

  release_envoy_map(map);
  return new_map;
}

// Based on Http::Utility::toRequestHeaders() but only used for these tests.
Http::ResponseHeaderMapPtr toResponseHeaders(envoy_headers headers) {
  Http::ResponseHeaderMapPtr transformed_headers = Http::ResponseHeaderMapImpl::create();
  for (envoy_map_size_t i = 0; i < headers.length; i++) {
    transformed_headers->addCopy(
        Http::LowerCaseString(Bridge::Utility::copyToString(headers.entries[i].key)),
        Bridge::Utility::copyToString(headers.entries[i].value));
  }
  // The C envoy_headers struct can be released now because the headers have been copied.
  release_envoy_headers(headers);
  return transformed_headers;
}

class InternalEngineTest : public testing::Test {
public:
  void SetUp() override {
    helper_handle_ = test::SystemHelperPeer::replaceSystemHelper();
    EXPECT_CALL(helper_handle_->mock_helper(), isCleartextPermitted(_))
        .WillRepeatedly(Return(true));
    EXPECT_CALL(helper_handle_->mock_helper(), getDefaultNetworkHandle())
        .Times(testing::AtMost(1))
        .WillOnce(Return(-1));
    EXPECT_CALL(helper_handle_->mock_helper(), getAllConnectedNetworks()).Times(testing::AtMost(1));
  }

  envoy_status_t runEngine(const std::unique_ptr<InternalEngine>& engine,
                           const Platform::EngineBuilder& builder, const Logger::Levels log_level) {
    auto bootstrap = builder.generateBootstrap();
    auto options = std::make_shared<Envoy::OptionsImplBase>();
    options->setConfigProto(std::move(bootstrap));
    options->setLogLevel(static_cast<spdlog::level::level_enum>(log_level));
    return engine->run(std::move(options));
  }

  Http::RequestHeaderMapPtr createLocalhostRequestHeaders(absl::string_view address) {
    auto headers = Http::Utility::createRequestHeaderMapPtr();
    headers->setScheme("http");
    headers->setMethod("GET");
    headers->setHost(address);
    headers->setPath("/");
    return headers;
  }

  void useMockDnsResolver(Platform::EngineBuilder& builder) {
    envoy::config::core::v3::TypedExtensionConfig dns_resolver_config;
    dns_resolver_config.set_name("envoy.test.mock_dns_resolver");
    envoy::test::mock_dns_resolver::v3::MockDnsResolverConfig config;
    std::ignore = dns_resolver_config.mutable_typed_config()->PackFrom(config);
    builder.setDnsResolver(dns_resolver_config);
  }

  void verifyDefaultNetworkAvailableRestartsDns(bool disable_dns_refresh_on_network_change) {
    EngineTestContext test_context{};
    absl::Notification first_resolve_done;
    absl::Notification dns_stopped;
    absl::Notification dns_restarted;
    absl::Notification second_resolve_started;

    auto logger = std::make_unique<EnvoyLogger>();
    logger->on_log_ = [&](Logger::Levels, const std::string& msg) {
      if (msg.find("main thread resolve complete for host 'foo.invalid:443'") !=
              std::string::npos &&
          !first_resolve_done.HasBeenNotified()) {
        first_resolve_done.Notify();
      } else if (msg.find("stopping DNS cache") != std::string::npos &&
                 !dns_stopped.HasBeenNotified()) {
        dns_stopped.Notify();
      } else if (msg.find("restarting DNS cache") != std::string::npos &&
                 !dns_restarted.HasBeenNotified()) {
        dns_restarted.Notify();
      } else if (dns_restarted.HasBeenNotified() &&
                 msg.find("starting main thread resolve for host='foo.invalid:443'") !=
                     std::string::npos &&
                 !second_resolve_started.HasBeenNotified()) {
        second_resolve_started.Notify();
      }
    };

    std::unique_ptr<InternalEngine> engine = std::make_unique<InternalEngine>(
        createDefaultEngineCallbacks(test_context), std::move(logger),
        /*event_tracker=*/nullptr);
    if (disable_dns_refresh_on_network_change) {
      engine->disableDnsRefreshOnNetworkChange(true);
    }
    Platform::EngineBuilder builder;
    builder.addDnsPreresolveHostnames({"foo.invalid"})
        .addDnsFailureRefreshSeconds(60, 120)
        .addDnsRefreshSeconds(60)
        .addRuntimeGuard("mobile_restart_dns_cache_on_network_available", true);
    useMockDnsResolver(builder);
    runEngine(engine, builder, LOG_LEVEL);
    ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(
        absl::Seconds(kDefaultTimeoutSec)));
    ASSERT_TRUE(
        first_resolve_done.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));

    engine->onDefaultNetworkUnavailable();
    ASSERT_TRUE(dns_stopped.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));

    engine->onDefaultNetworkAvailable();
    ASSERT_TRUE(dns_restarted.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
    ASSERT_TRUE(
        second_resolve_started.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));

    engine->terminate();
    ASSERT_TRUE(
        test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
  }

  void verifyDefaultNetworkAvailableKeepsConnection(bool unavailable_first) {
    TestServer test_server;
    test_server.start(TestServerType::HTTP1_WITHOUT_TLS);

    EngineTestContext test_context{};
    absl::Notification dns_stopped;
    absl::Notification dns_restarted;
    absl::Notification on_complete_notification;
    std::atomic<int> restart_logs{0};

    auto logger = std::make_unique<EnvoyLogger>();
    logger->on_log_ = [&](Logger::Levels, const std::string& msg) {
      if (msg.find("stopping DNS cache") != std::string::npos && !dns_stopped.HasBeenNotified()) {
        dns_stopped.Notify();
      } else if (msg.find("restarting DNS cache") != std::string::npos) {
        restart_logs.fetch_add(1);
        if (!dns_restarted.HasBeenNotified()) {
          dns_restarted.Notify();
        }
      }
    };

    std::unique_ptr<InternalEngine> engine = std::make_unique<InternalEngine>(
        createDefaultEngineCallbacks(test_context), std::move(logger),
        /*event_tracker=*/nullptr);
    Platform::EngineBuilder builder;
    builder.addRuntimeGuard("mobile_restart_dns_cache_on_network_available", true);
    // Also exercise the IPv6 filter update that runs when restart() restarts the cache.
    builder.addRuntimeGuard("dns_cache_set_ip_version_to_remove", true);
    auto bootstrap = builder.generateBootstrap();
    if (bootstrap->stats_config().stats_matcher().has_inclusion_list()) {
      bootstrap->mutable_stats_config()
          ->mutable_stats_matcher()
          ->mutable_inclusion_list()
          ->add_patterns()
          ->set_prefix("cluster.base_clear.upstream_cx_");
    }
    auto options = std::make_shared<Envoy::OptionsImplBase>();
    options->setConfigProto(std::move(bootstrap));
    options->setLogLevel(static_cast<spdlog::level::level_enum>(LOG_LEVEL));
    engine->run(std::move(options));
    ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(
        absl::Seconds(kDefaultTimeoutSec)));

    EnvoyStreamCallbacks stream_callbacks;
    stream_callbacks.on_complete_ = [&](envoy_stream_intel, envoy_final_stream_intel) {
      on_complete_notification.Notify();
    };
    envoy_stream_t stream = engine->initStream();
    engine->startStream(stream, std::move(stream_callbacks), false);
    engine->sendHeaders(stream, createLocalhostRequestHeaders(test_server.getAddress()), true);
    ASSERT_TRUE(
        on_complete_notification.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));

    EXPECT_THAT(engine->dumpStats(), testing::HasSubstr("upstream_cx_active: 1\n"));

    if (unavailable_first) {
      engine->onDefaultNetworkUnavailable();
      ASSERT_TRUE(dns_stopped.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
      engine->onDefaultNetworkAvailable();
      ASSERT_TRUE(dns_restarted.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
      EXPECT_THAT(engine->dumpStats(), testing::HasSubstr("upstream_cx_active: 1\n"));
      EXPECT_EQ(restart_logs.load(), 1);
    } else {
      engine->onDefaultNetworkAvailable();
      // restart() logs before it re-arms any timer and dumpStats() runs on the main dispatcher
      // after the posted restart(), so no log means restart() returned early.
      EXPECT_THAT(engine->dumpStats(), testing::HasSubstr("upstream_cx_active: 1\n"));
      EXPECT_EQ(restart_logs.load(), 0);
    }

    test_server.shutdown();
    engine->terminate();
    ASSERT_TRUE(
        test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
  }

  std::unique_ptr<TestEngine> engine_;

private:
  std::unique_ptr<test::SystemHelperPeer::Handle> helper_handle_;
};

TEST_F(InternalEngineTest, EarlyExit) {
  EngineTestContext test_context{};
  engine_ = std::make_unique<TestEngine>(createDefaultEngineCallbacks(test_context), LOG_LEVEL);
  ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(absl::Seconds(10)));

  ASSERT_EQ(engine_->terminate(), ENVOY_SUCCESS);
  ASSERT_TRUE(engine_->isTerminated());
  ASSERT_TRUE(test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(10)));

  engine_->engine_->startStream(0, {}, false);

  engine_.reset();
}

TEST_F(InternalEngineTest, AccessEngineAfterInitialization) {
  EngineTestContext test_context{};
  engine_ = std::make_unique<TestEngine>(createDefaultEngineCallbacks(test_context), LOG_LEVEL);
  engine_->handle();
  ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(absl::Seconds(10)));

  absl::Notification getClusterManagerInvoked;
  // Running engine functions should work because the engine is running
  EXPECT_THAT(engine_->engine_->dumpStats(), testing::HasSubstr("runtime.load_success: 2\n"));

  engine_->terminate();
  ASSERT_TRUE(engine_->isTerminated());

  // Now that the engine has been shut down, we no longer expect scheduling to work.
  EXPECT_EQ("", engine_->engine_->dumpStats());

  engine_.reset();
}

TEST_F(InternalEngineTest, RecordCounter) {
  EngineTestContext test_context{};
  std::unique_ptr<InternalEngine> engine = std::make_unique<InternalEngine>(
      createDefaultEngineCallbacks(test_context), /*logger=*/nullptr, /*event_tracker=*/nullptr);

  Platform::EngineBuilder builder;
  runEngine(engine, builder, LOG_LEVEL);

  ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(
      absl::Seconds(kDefaultTimeoutSec)));
  EXPECT_EQ(ENVOY_SUCCESS, engine->recordCounterInc("counter", envoy_stats_notags, 1));

  engine->terminate();
  ASSERT_TRUE(
      test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
}

TEST_F(InternalEngineTest, Logger) {
  EngineTestContext test_context{};
  auto logger = std::make_unique<EnvoyLogger>();
  logger->on_log_ = [&](Logger::Levels, const std::string&) {
    if (!test_context.on_log.HasBeenNotified()) {
      test_context.on_log.Notify();
    }
  };
  logger->on_exit_ = [&] { test_context.on_log_exit.Notify(); };
  std::unique_ptr<InternalEngine> engine = std::make_unique<InternalEngine>(
      createDefaultEngineCallbacks(test_context), std::move(logger), /*event_tracker=*/nullptr);
  Platform::EngineBuilder builder;
  runEngine(engine, builder, LOG_LEVEL);

  ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(
      absl::Seconds(kDefaultTimeoutSec)));
  ASSERT_TRUE(
      test_context.on_log.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));

  engine->terminate();
  engine.reset();
  ASSERT_TRUE(
      test_context.on_log_exit.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
  ASSERT_TRUE(
      test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
}

TEST_F(InternalEngineTest, EventTrackerRegistersDefaultAPI) {
  EngineTestContext test_context{};

  std::unique_ptr<InternalEngine> engine = std::make_unique<InternalEngine>(
      createDefaultEngineCallbacks(test_context), /*logger=*/nullptr, /*event_tracker=*/nullptr);
  Platform::EngineBuilder builder;
  runEngine(engine, builder, LOG_LEVEL);

  // A default event tracker is registered in external API registry.
  const auto registered_event_tracker = static_cast<std::unique_ptr<EnvoyEventTracker>*>(
      Api::External::retrieveApi(ENVOY_EVENT_TRACKER_API_NAME));
  EXPECT_TRUE(registered_event_tracker != nullptr && *registered_event_tracker == nullptr);

  ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(
      absl::Seconds(kDefaultTimeoutSec)));
  // Simulate a failed assertion by invoking a debug assertion failure
  // record action.
  // Verify that no crash if the assertion fails when no real event
  // tracker is passed at engine's initialization time.
  Assert::invokeDebugAssertionFailureRecordActionForAssertMacroUseOnly("foo_location");

  engine->terminate();
  ASSERT_TRUE(
      test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
}

TEST_F(InternalEngineTest, EventTrackerRegistersAPI) {
  EngineTestContext test_context{};

  auto event_tracker = std::make_unique<EnvoyEventTracker>();
  event_tracker->on_track_ = [&](const absl::flat_hash_map<std::string, std::string>& events) {
    if (events.count("foo") && events.at("foo") == "bar") {
      test_context.on_event.Notify();
    }
  };

  std::unique_ptr<InternalEngine> engine = std::make_unique<InternalEngine>(
      createDefaultEngineCallbacks(test_context), /*logger=*/nullptr, std::move(event_tracker));
  Platform::EngineBuilder builder;
  runEngine(engine, builder, LOG_LEVEL);

  ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(
      absl::Seconds(kDefaultTimeoutSec)));
  const auto registered_event_tracker = static_cast<std::unique_ptr<EnvoyEventTracker>*>(
      Api::External::retrieveApi(ENVOY_EVENT_TRACKER_API_NAME));
  EXPECT_TRUE(registered_event_tracker != nullptr && *registered_event_tracker != nullptr);

  (*registered_event_tracker)->on_track_({{"foo", "bar"}});

  ASSERT_TRUE(
      test_context.on_event.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
  engine->terminate();
  ASSERT_TRUE(
      test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
}

TEST_F(InternalEngineTest, EventTrackerRegistersAssertionFailureRecordAction) {
  EngineTestContext test_context{};

  auto event_tracker = std::make_unique<EnvoyEventTracker>();
  event_tracker->on_track_ = [&](const absl::flat_hash_map<std::string, std::string>& events) {
    if (events.count("name") && events.at("name") == "assertion") {
      EXPECT_EQ(events.at("location"), "foo_location");
      test_context.on_event.Notify();
    }
  };

  std::unique_ptr<InternalEngine> engine = std::make_unique<InternalEngine>(
      createDefaultEngineCallbacks(test_context), /*logger=*/nullptr, std::move(event_tracker));
  Platform::EngineBuilder builder;
  runEngine(engine, builder, LOG_LEVEL);

  ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(
      absl::Seconds(kDefaultTimeoutSec)));
  // Simulate a failed assertion by invoking a debug assertion failure
  // record action.
  // Verify that an envoy event is emitted when an event tracker is passed
  // at engine's initialization time.
  Assert::invokeDebugAssertionFailureRecordActionForAssertMacroUseOnly("foo_location");

  ASSERT_TRUE(
      test_context.on_event.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
  engine->terminate();
  ASSERT_TRUE(
      test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
}

TEST_F(InternalEngineTest, EventTrackerRegistersEnvoyBugRecordAction) {
  EngineTestContext test_context{};

  auto event_tracker = std::make_unique<EnvoyEventTracker>();
  event_tracker->on_track_ = [&](const absl::flat_hash_map<std::string, std::string>& events) {
    if (events.count("name") && events.at("name") == "bug") {
      EXPECT_EQ(events.at("location"), "foo_location");
      test_context.on_event.Notify();
    }
  };

  std::unique_ptr<InternalEngine> engine = std::make_unique<InternalEngine>(
      createDefaultEngineCallbacks(test_context), /*logger=*/nullptr, std::move(event_tracker));

  Platform::EngineBuilder builder;
  runEngine(engine, builder, LOG_LEVEL);

  ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(
      absl::Seconds(kDefaultTimeoutSec)));
  // Simulate an envoy bug by invoking an Envoy bug failure
  // record action.
  // Verify that an envoy event is emitted when an event tracker is passed
  // at engine's initialization time.
  Assert::invokeEnvoyBugFailureRecordActionForEnvoyBugMacroUseOnly("foo_location");

  ASSERT_TRUE(
      test_context.on_event.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
  engine->terminate();
  ASSERT_TRUE(
      test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
}

TEST_F(InternalEngineTest, BasicStream) {
  TestServer test_server;
  test_server.start(TestServerType::HTTP1_WITHOUT_TLS);

  EngineTestContext test_context{};
  std::unique_ptr<InternalEngine> engine = std::make_unique<InternalEngine>(
      createDefaultEngineCallbacks(test_context), /*logger=*/nullptr, /*event_tracker=*/nullptr);

  envoy::extensions::filters::http::buffer::v3::Buffer buffer;
  buffer.mutable_max_request_bytes()->set_value(65000);
  Protobuf::Any typed_config;
  typed_config.set_type_url("type.googleapis.com/envoy.extensions.filters.http.buffer.v3.Buffer");
  std::string serialized_buffer;
  std::ignore = buffer.SerializeToString(&serialized_buffer);
  typed_config.set_value(serialized_buffer);

  Platform::EngineBuilder builder;
  builder.addNativeFilter("buffer", typed_config);
  runEngine(engine, builder, LOG_LEVEL);

  ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(absl::Seconds(10)));

  absl::Notification on_complete_notification;
  EnvoyStreamCallbacks stream_callbacks;
  stream_callbacks.on_headers_ = [&](const Http::ResponseHeaderMap& headers, bool /* end_stream */,
                                     envoy_stream_intel) {
    EXPECT_EQ(headers.Status()->value().getStringView(), "200");
  };
  stream_callbacks.on_complete_ = [&](envoy_stream_intel, envoy_final_stream_intel) {
    on_complete_notification.Notify();
  };

  envoy_stream_t stream = engine->initStream();

  engine->startStream(stream, std::move(stream_callbacks), false);

  engine->sendHeaders(stream, createLocalhostRequestHeaders(test_server.getAddress()), false);
  engine->sendData(stream, std::make_unique<Buffer::OwnedImpl>("request body"), false);
  engine->sendTrailers(stream, Http::Utility::createRequestTrailerMapPtr());

  ASSERT_TRUE(on_complete_notification.WaitForNotificationWithTimeout(absl::Seconds(10)));

  test_server.shutdown();
  engine->terminate();

  ASSERT_TRUE(test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(10)));
}

TEST_F(InternalEngineTest, ResetStream) {
  EngineTestContext test_context{};
  // There is nothing functional about the config used to run the engine, as the created stream is
  // immediately reset.
  std::unique_ptr<InternalEngine> engine = std::make_unique<InternalEngine>(
      createDefaultEngineCallbacks(test_context), /*logger=*/nullptr, /*event_tracker=*/nullptr);
  Platform::EngineBuilder builder;
  runEngine(engine, builder, LOG_LEVEL);

  ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(absl::Seconds(10)));

  absl::Notification on_cancel_notification;
  EnvoyStreamCallbacks stream_callbacks;
  stream_callbacks.on_cancel_ = [&](envoy_stream_intel, envoy_final_stream_intel) {
    on_cancel_notification.Notify();
  };

  envoy_stream_t stream = engine->initStream();

  engine->startStream(stream, std::move(stream_callbacks), false);

  engine->cancelStream(stream);

  ASSERT_TRUE(on_cancel_notification.WaitForNotificationWithTimeout(absl::Seconds(10)));

  engine->terminate();

  ASSERT_TRUE(test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(10)));
}

TEST_F(InternalEngineTest, RegisterPlatformApi) {
  EngineTestContext test_context{};
  // Using the minimal envoy mobile config that allows for running the engine.
  std::unique_ptr<InternalEngine> engine = std::make_unique<InternalEngine>(
      createDefaultEngineCallbacks(test_context), /*logger=*/nullptr, /*event_tracker=*/nullptr);
  Platform::EngineBuilder builder;
  runEngine(engine, builder, LOG_LEVEL);

  ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(absl::Seconds(10)));

  uint64_t fake_api;
  Envoy::Api::External::registerApi("api", &fake_api);

  engine->terminate();

  ASSERT_TRUE(test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(10)));
}

TEST_F(InternalEngineTest, ResetConnectivityState) {
  EngineTestContext test_context{};
  std::unique_ptr<InternalEngine> engine = std::make_unique<InternalEngine>(
      createDefaultEngineCallbacks(test_context), /*logger=*/nullptr, /*event_tracker=*/nullptr);
  Platform::EngineBuilder builder;
  runEngine(engine, builder, LOG_LEVEL);
  ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(
      absl::Seconds(kDefaultTimeoutSec)));

  ASSERT_EQ(ENVOY_SUCCESS, engine->resetConnectivityState());

  engine->terminate();
  ASSERT_TRUE(
      test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
}

TEST_F(InternalEngineTest, DefaultNetworkAvailableRestartsStoppedDnsCache) {
  verifyDefaultNetworkAvailableRestartsDns(/*disable_dns_refresh_on_network_change=*/false);
}

TEST_F(InternalEngineTest, DefaultNetworkAvailableWithoutUnavailableDoesNothing) {
  verifyDefaultNetworkAvailableKeepsConnection(/*unavailable_first=*/false);
}

TEST_F(InternalEngineTest, DefaultNetworkAvailableKeepsConnectionAcrossDnsRestart) {
  verifyDefaultNetworkAvailableKeepsConnection(/*unavailable_first=*/true);
}

TEST_F(InternalEngineTest, DefaultNetworkAvailableRestartsDnsWhenRefreshOnNetworkChangeDisabled) {
  verifyDefaultNetworkAvailableRestartsDns(/*disable_dns_refresh_on_network_change=*/true);
}

TEST_F(InternalEngineTest, DefaultNetworkAvailableDoesNotRestartDnsWhenRuntimeGuardDisabled) {
  EngineTestContext test_context{};
  absl::Notification dns_stopped;
  std::atomic<int> restart_logs{0};

  auto logger = std::make_unique<EnvoyLogger>();
  logger->on_log_ = [&](Logger::Levels, const std::string& msg) {
    if (msg.find("stopping DNS cache") != std::string::npos && !dns_stopped.HasBeenNotified()) {
      dns_stopped.Notify();
    } else if (msg.find("restarting DNS cache") != std::string::npos) {
      restart_logs.fetch_add(1);
    }
  };

  std::unique_ptr<InternalEngine> engine = std::make_unique<InternalEngine>(
      createDefaultEngineCallbacks(test_context), std::move(logger),
      /*event_tracker=*/nullptr);
  Platform::EngineBuilder builder;
  useMockDnsResolver(builder);
  // mobile_restart_dns_cache_on_network_available is off by default.
  runEngine(engine, builder, LOG_LEVEL);
  ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(
      absl::Seconds(kDefaultTimeoutSec)));

  engine->onDefaultNetworkUnavailable();
  ASSERT_TRUE(dns_stopped.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));

  engine->onDefaultNetworkAvailable();
  // restart() logs before it re-arms any timer and dumpStats() runs on the main dispatcher after
  // the posted restart(), so no log means restart() was skipped.
  engine->dumpStats();
  EXPECT_EQ(restart_logs.load(), 0);

  engine->terminate();
  ASSERT_TRUE(
      test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
}

namespace {

// Controls the outcome of InternalEngine::probeAndGetLocalAddr(AF_INET6) by intercepting only
// connects to the IPv6 probe address (2001:4860:4860::8888:53) and their subsequent getsockname()
// calls. Assumes the host can create an AF_INET6 datagram socket.
class FakeIpv6ProbeOsSysCalls : public Api::OsSysCallsImpl {
public:
  Api::SysCallIntResult connect(os_fd_t sockfd, const sockaddr* addr, socklen_t addrlen) override {
    if (isIpv6ProbeAddr(addr, addrlen)) {
      probe_count.fetch_add(1);
      if (!has_ipv6.load()) {
        return {-1, ENETUNREACH};
      }
      absl::MutexLock lock(mutex_);
      probe_fds_.insert(sockfd);
      return {0, 0};
    }
    return Api::OsSysCallsImpl::connect(sockfd, addr, addrlen);
  }

  Api::SysCallIntResult getsockname(os_fd_t sockfd, sockaddr* addr, socklen_t* addrlen) override {
    bool is_probe_fd = false;
    {
      absl::MutexLock lock(mutex_);
      is_probe_fd = probe_fds_.erase(sockfd) > 0;
    }
    if (is_probe_fd) {
      const auto local_addr = Network::Utility::parseInternetAddressNoThrow(
          "2001:db8::1", /*port=*/12345, /*v6only=*/true);
      if (addr == nullptr || addrlen == nullptr || *addrlen < local_addr->sockAddrLen()) {
        return {-1, EINVAL};
      }
      memcpy(addr, local_addr->sockAddr(), local_addr->sockAddrLen());
      *addrlen = local_addr->sockAddrLen();
      return {0, 0};
    }
    return Api::OsSysCallsImpl::getsockname(sockfd, addr, addrlen);
  }

  std::atomic<bool> has_ipv6{true};
  std::atomic<int> probe_count{0};

private:
  static bool isIpv6ProbeAddr(const sockaddr* addr, socklen_t addrlen) {
    const auto probe_addr = Network::Utility::parseInternetAddressNoThrow(
        "2001:4860:4860::8888", /*port=*/53, /*v6only=*/true);
    return addr != nullptr && addrlen == probe_addr->sockAddrLen() &&
           memcmp(addr, probe_addr->sockAddr(), probe_addr->sockAddrLen()) == 0;
  }

  absl::Mutex mutex_;
  absl::flat_hash_set<os_fd_t> probe_fds_ ABSL_GUARDED_BY(mutex_);
};

class DualStackTestDnsResolver : public Network::DnsResolver {
public:
  explicit DualStackTestDnsResolver(const std::atomic<bool>& return_addresses)
      : return_addresses_(return_addresses) {}

  Network::ActiveDnsQuery* resolve(const std::string& dns_name,
                                   Network::DnsLookupFamily /*dns_lookup_family*/,
                                   ResolveCb callback) override {
    std::list<Network::DnsResponse> responses;
    if (dns_name == "dualstack.test" && return_addresses_.load()) {
      responses.emplace_back(
          Network::Utility::parseInternetAddressNoThrow("2001:db8::2", /*port=*/0, /*v6only=*/true),
          std::chrono::seconds(60));
      responses.emplace_back(
          Network::Utility::parseInternetAddressNoThrow("192.0.2.2", /*port=*/0, /*v6only=*/true),
          std::chrono::seconds(60));
      callback(Network::DnsResolver::ResolutionStatus::Completed, "dualstack_test",
               std::move(responses));
      return nullptr;
    }
    callback(Network::DnsResolver::ResolutionStatus::Failure, "dualstack_test_failure",
             std::move(responses));
    return nullptr;
  }

  void resetNetworking() override {}

private:
  const std::atomic<bool>& return_addresses_;
};

class DualStackTestDnsResolverFactory : public Network::DnsResolverFactory {
public:
  explicit DualStackTestDnsResolverFactory(const std::atomic<bool>& return_addresses)
      : return_addresses_(return_addresses) {}

  absl::StatusOr<Network::DnsResolverSharedPtr> createDnsResolver(
      Event::Dispatcher& /*dispatcher*/, Api::Api& /*api*/,
      const envoy::config::core::v3::TypedExtensionConfig& /*config*/) const override {
    return std::make_shared<DualStackTestDnsResolver>(return_addresses_);
  }

  std::string name() const override { return "envoy.test.dualstack_dns_resolver"; }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Empty>();
  }

private:
  const std::atomic<bool>& return_addresses_;
};

} // namespace

TEST_F(InternalEngineTest, DefaultNetworkAvailableFiltersRestartedDnsWithUpdatedIpVersion) {
  EngineTestContext test_context{};
  absl::Notification first_resolve_done;
  absl::Notification second_resolve_done;
  absl::Notification dns_stopped;
  absl::Notification stream_done;
  absl::Mutex resolve_log_mutex;
  std::string second_resolve_log;
  std::atomic<bool> return_addresses{false};

  FakeIpv6ProbeOsSysCalls sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> sys_calls_injector(&sys_calls);
  DualStackTestDnsResolverFactory resolver_factory(return_addresses);
  Registry::InjectFactory<Network::DnsResolverFactory> resolver_injector(resolver_factory);

  auto logger = std::make_unique<EnvoyLogger>();
  logger->on_log_ = [&](Logger::Levels, const std::string& msg) {
    if (msg.find("main thread resolve complete for host 'dualstack.test:80'") !=
        std::string::npos) {
      if (!first_resolve_done.HasBeenNotified()) {
        first_resolve_done.Notify();
      } else if (!second_resolve_done.HasBeenNotified()) {
        {
          absl::MutexLock lock(resolve_log_mutex);
          second_resolve_log = msg;
        }
        second_resolve_done.Notify();
      }
    } else if (msg.find("stopping DNS cache") != std::string::npos &&
               !dns_stopped.HasBeenNotified()) {
      dns_stopped.Notify();
    }
  };

  std::unique_ptr<InternalEngine> engine = std::make_unique<InternalEngine>(
      createDefaultEngineCallbacks(test_context), std::move(logger),
      /*event_tracker=*/nullptr);
  engine->disableDnsRefreshOnNetworkChange(true);

  Platform::EngineBuilder builder;
  builder.addRuntimeGuard("mobile_restart_dns_cache_on_network_available", true);
  builder.addRuntimeGuard("dns_cache_set_ip_version_to_remove", true);
  envoy::config::core::v3::TypedExtensionConfig dns_resolver_config;
  dns_resolver_config.set_name("envoy.test.dualstack_dns_resolver");
  Protobuf::Empty empty_config;
  std::ignore = dns_resolver_config.mutable_typed_config()->PackFrom(empty_config);
  builder.setDnsResolver(dns_resolver_config);

  runEngine(engine, builder, LOG_LEVEL);
  ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(
      absl::Seconds(kDefaultTimeoutSec)));

  auto notify_stream_done = [&stream_done]() {
    if (!stream_done.HasBeenNotified()) {
      stream_done.Notify();
    }
  };
  EnvoyStreamCallbacks stream_callbacks;
  stream_callbacks.on_complete_ =
      [notify_stream_done](envoy_stream_intel, envoy_final_stream_intel) { notify_stream_done(); };
  stream_callbacks.on_error_ = [notify_stream_done](const EnvoyError&, envoy_stream_intel,
                                                    envoy_final_stream_intel) {
    notify_stream_done();
  };
  stream_callbacks.on_cancel_ = [notify_stream_done](envoy_stream_intel, envoy_final_stream_intel) {
    notify_stream_done();
  };
  envoy_stream_t stream = engine->initStream();
  engine->startStream(stream, std::move(stream_callbacks), false);
  engine->sendHeaders(stream, createLocalhostRequestHeaders("dualstack.test"), true);
  ASSERT_TRUE(first_resolve_done.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
  ASSERT_TRUE(stream_done.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));

  engine->onDefaultNetworkUnavailable();
  ASSERT_TRUE(dns_stopped.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));

  sys_calls.has_ipv6.store(false);
  return_addresses.store(true);

  engine->onDefaultNetworkAvailable();
  ASSERT_TRUE(
      second_resolve_done.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));

  {
    absl::MutexLock lock(resolve_log_mutex);
    EXPECT_THAT(second_resolve_log, testing::HasSubstr("192.0.2.2"));
    EXPECT_THAT(second_resolve_log, testing::Not(testing::HasSubstr("2001:db8::2")));
  }

  engine->terminate();
  ASSERT_TRUE(
      test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
}

TEST_F(InternalEngineTest, DefaultNetworkAvailableDoesNotProbeIpv6WhenCacheNotStopped) {
  EngineTestContext test_context{};
  FakeIpv6ProbeOsSysCalls sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> sys_calls_injector(&sys_calls);

  std::unique_ptr<InternalEngine> engine = std::make_unique<InternalEngine>(
      createDefaultEngineCallbacks(test_context), /*logger=*/nullptr,
      /*event_tracker=*/nullptr);
  Platform::EngineBuilder builder;
  useMockDnsResolver(builder);
  builder.addRuntimeGuard("mobile_restart_dns_cache_on_network_available", true);
  builder.addRuntimeGuard("dns_cache_set_ip_version_to_remove", true);
  runEngine(engine, builder, LOG_LEVEL);
  ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(
      absl::Seconds(kDefaultTimeoutSec)));

  // Fence startup work on the main dispatcher before capturing the baseline probe count.
  engine->dumpStats();
  const int probes_before = sys_calls.probe_count.load();

  engine->onDefaultNetworkAvailable();
  engine->dumpStats();
  EXPECT_EQ(sys_calls.probe_count.load(), probes_before);

  engine->terminate();
  ASSERT_TRUE(
      test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
}

TEST_F(InternalEngineTest, DefaultNetworkAvailableDoesNotProbeIpv6WhenFilterGuardDisabled) {
  EngineTestContext test_context{};
  absl::Notification dns_stopped;
  absl::Notification dns_restarted;
  FakeIpv6ProbeOsSysCalls sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> sys_calls_injector(&sys_calls);

  auto logger = std::make_unique<EnvoyLogger>();
  logger->on_log_ = [&](Logger::Levels, const std::string& msg) {
    if (msg.find("stopping DNS cache") != std::string::npos && !dns_stopped.HasBeenNotified()) {
      dns_stopped.Notify();
    } else if (msg.find("restarting DNS cache") != std::string::npos &&
               !dns_restarted.HasBeenNotified()) {
      dns_restarted.Notify();
    }
  };

  std::unique_ptr<InternalEngine> engine = std::make_unique<InternalEngine>(
      createDefaultEngineCallbacks(test_context), std::move(logger),
      /*event_tracker=*/nullptr);
  Platform::EngineBuilder builder;
  useMockDnsResolver(builder);
  builder.addRuntimeGuard("mobile_restart_dns_cache_on_network_available", true);
  runEngine(engine, builder, LOG_LEVEL);
  ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(
      absl::Seconds(kDefaultTimeoutSec)));

  engine->onDefaultNetworkUnavailable();
  ASSERT_TRUE(dns_stopped.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));

  const int probes_before = sys_calls.probe_count.load();

  engine->onDefaultNetworkAvailable();
  ASSERT_TRUE(dns_restarted.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
  engine->dumpStats();
  EXPECT_EQ(sys_calls.probe_count.load(), probes_before);

  engine->terminate();
  ASSERT_TRUE(
      test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(kDefaultTimeoutSec)));
}

TEST_F(InternalEngineTest, ThreadCreationFailed) {
  EngineTestContext test_context{};
  auto thread_factory = std::make_unique<Thread::MockPosixThreadFactory>();
  EXPECT_CALL(*thread_factory, createThread(_, _, false)).WillOnce(Return(ByMove(nullptr)));
  std::unique_ptr<InternalEngine> engine(new InternalEngine(
      createDefaultEngineCallbacks(test_context), {}, {}, {}, {}, std::move(thread_factory)));
  engine->disableDnsRefreshOnNetworkChange(false);
  Platform::EngineBuilder builder;
  envoy_status_t status = runEngine(engine, builder, LOG_LEVEL);
  EXPECT_EQ(status, ENVOY_FAILURE);
  // Calling `terminate()` should not crash.
  EXPECT_EQ(engine->terminate(), ENVOY_FAILURE);
}

class ThreadPriorityInternalEngineTest : public InternalEngineTest {
protected:
  // Starts an InternalEngine with the given priority and runs a request so the engine thread
  // priority can be retrieved.
  // Returns the engine's main thread priority.
  int startEngineWithPriority(const int thread_priority) {
    TestServer test_server;
    test_server.start(TestServerType::HTTP1_WITHOUT_TLS);

    EngineTestContext test_context{};
    std::unique_ptr<InternalEngine> engine = std::make_unique<InternalEngine>(
        createDefaultEngineCallbacks(test_context), /*logger=*/nullptr, /*event_tracker=*/nullptr,
        thread_priority);
    Platform::EngineBuilder builder;
    runEngine(engine, builder, LOG_LEVEL);

    struct CallbackContext {
      absl::Notification on_complete_notification;
      int thread_priority = 0;
    };

    CallbackContext context;
    EnvoyStreamCallbacks stream_callbacks;
    stream_callbacks.on_headers_ = [&](const Http::ResponseHeaderMap&, bool /* end_stream */,
                                       envoy_stream_intel) {
      // Gets the thread priority, so we can check that it's the same thread priority we set.
      context.thread_priority = engine->threadFactory().currentThreadPriority();
    };
    stream_callbacks.on_complete_ = [&](envoy_stream_intel, envoy_final_stream_intel) {
      context.on_complete_notification.Notify();
    };

    envoy_stream_t stream = engine->initStream();
    engine->startStream(stream, std::move(stream_callbacks), false);
    engine->sendHeaders(stream, createLocalhostRequestHeaders(test_server.getAddress()), false);
    engine->sendData(stream, std::make_unique<Buffer::OwnedImpl>("request body"), true);

    EXPECT_TRUE(context.on_complete_notification.WaitForNotificationWithTimeout(absl::Seconds(10)));
    test_server.shutdown();
    engine->terminate();
    EXPECT_TRUE(test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(10)));

    return context.thread_priority;
  }
};

TEST_F(ThreadPriorityInternalEngineTest, SetThreadPriority) {
  const int expected_thread_priority = 10;
  const int actual_thread_priority = startEngineWithPriority(expected_thread_priority);
  EXPECT_EQ(actual_thread_priority, expected_thread_priority);
}

TEST_F(ThreadPriorityInternalEngineTest, SetOutOfRangeThreadPriority) {
  // 102 is outside the range of acceptable thread priorities on all platforms.
  const int expected_thread_priority = 102;
  const int actual_thread_priority = startEngineWithPriority(expected_thread_priority);
  // The `setpriority` system call doesn't define what happens when the thread priority is out of
  // range, and the behavior could be system dependent. On Linux, if the supplied priority value
  // is greater than 19, then the thread priority value that gets set is 19. But since the behavior
  // could be system dependent, we just verify that the thread priority that gets set is not the
  // out-of-range one that we initialized the engine with.
  EXPECT_NE(actual_thread_priority, expected_thread_priority);
}

TEST_F(InternalEngineTest, MultipleListenersStream) {
  TestServer test_server;
  test_server.start(TestServerType::HTTP1_WITHOUT_TLS);

  EngineTestContext test_context{};
  std::unique_ptr<InternalEngine> engine = std::make_unique<InternalEngine>(
      createDefaultEngineCallbacks(test_context), /*logger=*/nullptr,
      /*event_tracker=*/nullptr, /*thread_priority=*/std::nullopt,
      /*high_watermark=*/std::nullopt, /*enable_logger=*/true,
      /*use_worker_thread=*/true);

  Platform::EngineBuilder builder;
  builder.enableWorkerThread(true);
  auto bootstrap = builder.generateBootstrap();

  // Add a second listener by cloning the first one and renaming it.
  ASSERT_GT(bootstrap->static_resources().listeners_size(), 0);
  auto* listener1 = bootstrap->mutable_static_resources()->mutable_listeners(0);
  // Ensure it has the expected name.
  ASSERT_EQ(listener1->name(), "base_api_listener");

  auto* listener2 = bootstrap->mutable_static_resources()->add_listeners();
  listener2->CopyFrom(*listener1);
  listener2->set_name("second_api_listener");

  // Run engine with mutated bootstrap.
  auto options = std::make_shared<Envoy::OptionsImplBase>();
  options->setConfigProto(std::move(bootstrap));
  options->setLogLevel(static_cast<spdlog::level::level_enum>(LOG_LEVEL));
  engine->run(std::move(options));

  ASSERT_TRUE(test_context.on_engine_running.WaitForNotificationWithTimeout(absl::Seconds(10)));

  // Start stream on first listener.
  {
    absl::Notification on_complete_notification;
    EnvoyStreamCallbacks stream_callbacks;
    stream_callbacks.on_headers_ = [&](const Http::ResponseHeaderMap& headers,
                                       bool /* end_stream */, envoy_stream_intel) {
      EXPECT_EQ(headers.Status()->value().getStringView(), "200");
    };
    stream_callbacks.on_complete_ = [&](envoy_stream_intel, envoy_final_stream_intel) {
      on_complete_notification.Notify();
    };

    envoy_stream_t stream = engine->initStream();
    // Explicitly specify "base_api_listener"
    engine->startStream(stream, std::move(stream_callbacks), false, "base_api_listener");

    engine->sendHeaders(stream, createLocalhostRequestHeaders(test_server.getAddress()), false);
    engine->sendData(stream, std::make_unique<Buffer::OwnedImpl>("request body"), false);
    engine->sendTrailers(stream, Http::Utility::createRequestTrailerMapPtr());

    ASSERT_TRUE(on_complete_notification.WaitForNotificationWithTimeout(absl::Seconds(10)));
  }

  // Start stream on second listener.
  {
    absl::Notification on_complete_notification;
    EnvoyStreamCallbacks stream_callbacks;
    stream_callbacks.on_headers_ = [&](const Http::ResponseHeaderMap& headers,
                                       bool /* end_stream */, envoy_stream_intel) {
      EXPECT_EQ(headers.Status()->value().getStringView(), "200");
    };
    stream_callbacks.on_complete_ = [&](envoy_stream_intel, envoy_final_stream_intel) {
      on_complete_notification.Notify();
    };

    envoy_stream_t stream = engine->initStream();
    // Explicitly specify "second_api_listener"
    engine->startStream(stream, std::move(stream_callbacks), false, "second_api_listener");

    engine->sendHeaders(stream, createLocalhostRequestHeaders(test_server.getAddress()), false);
    engine->sendData(stream, std::make_unique<Buffer::OwnedImpl>("request body"), false);
    engine->sendTrailers(stream, Http::Utility::createRequestTrailerMapPtr());

    ASSERT_TRUE(on_complete_notification.WaitForNotificationWithTimeout(absl::Seconds(10)));
  }

  test_server.shutdown();
  engine->terminate();

  ASSERT_TRUE(test_context.on_exit.WaitForNotificationWithTimeout(absl::Seconds(10)));
}

} // namespace Envoy
