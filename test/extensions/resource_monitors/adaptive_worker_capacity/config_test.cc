#include <chrono>
#include <limits>
#include <memory>
#include <optional>

#include "envoy/api/os_sys_calls.h"
#include "envoy/common/platform.h"
#include "envoy/common/time.h"
#include "envoy/event/evwatch.h"
#include "envoy/event/file_event.h"
#include "envoy/extensions/resource_monitors/adaptive_worker_capacity/v3/adaptive_worker_capacity.pb.h"
#include "envoy/extensions/resource_monitors/adaptive_worker_capacity/v3/adaptive_worker_capacity.pb.validate.h"
#include "envoy/registry/registry.h"
#include "envoy/server/factory_context.h"
#include "envoy/server/resource_monitor.h"
#include "envoy/server/resource_monitor_config.h"

#include "source/common/api/os_sys_calls_impl.h"
#include "source/common/event/libevent.h"
#include "source/common/protobuf/message_validator_impl.h"
#include "source/common/thread_local/thread_local_impl.h"
#include "source/extensions/resource_monitors/adaptive_worker_capacity/adaptive_worker_capacity_monitor.h"
#include "source/server/resource_monitor_config_impl.h"

#include "test/mocks/event/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/server/options.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/utility.h"

#include "absl/status/status.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace ResourceMonitors {
namespace AdaptiveWorkerCapacity {
namespace {

using envoy::extensions::resource_monitors::adaptive_worker_capacity::v3::
    AdaptiveWorkerCapacityConfig;

class MockCallbacks : public Server::ResourceUpdateCallbacks {
public:
  MOCK_METHOD(void, onSuccess, (const Server::ResourceUsage&), (override));
  MOCK_METHOD(void, onFailure, (const absl::Status&), (override));
};

class TestIdleObserver : public Event::Evwatch::Observer {
public:
  TestIdleObserver(Event::Dispatcher& dispatcher, Event::SimulatedTimeSystem& time_system)
      : dispatcher_(dispatcher), time_system_(time_system),
        os_sys_calls_(Api::OsSysCallsSingleton::get()) {}

  ~TestIdleObserver() override {
    if (registered_) {
      dispatcher_.unregisterEvwatchObserver(*this);
    }
    file_event_.reset();
    if (SOCKET_VALID(fds_[0])) {
      os_sys_calls_.close(fds_[0]);
    }
    if (SOCKET_VALID(fds_[1])) {
      os_sys_calls_.close(fds_[1]);
    }
  }

  bool initialize() {
    if (os_sys_calls_.socketpair(ENVOY_DEFAULT_PIPE_TYPE, SOCK_STREAM, 0, fds_).return_value_ !=
        0) {
      return false;
    }
    if (os_sys_calls_.setsocketblocking(fds_[0], false).return_value_ != 0 ||
        os_sys_calls_.setsocketblocking(fds_[1], false).return_value_ != 0) {
      return false;
    }
    file_event_ = dispatcher_.createFileEvent(
        fds_[0],
        [this](uint32_t) {
          char buf[16];
          os_sys_calls_.recv(fds_[0], buf, sizeof(buf), 0);
          dispatcher_.exit();
          return absl::OkStatus();
        },
        Event::FileTriggerType::Level, Event::FileReadyType::Read);
    if (file_event_ == nullptr) {
      return false;
    }
    dispatcher_.registerEvwatchObserver(*this);
    registered_ = true;
    return true;
  }

  void setNextIdle(std::chrono::milliseconds idle) { next_idle_ = idle; }

  void onPrepare(MonotonicTime /*prepare_time*/,
                 std::optional<MonotonicTime::duration> timeout) override {
    if (next_idle_ > std::chrono::milliseconds::zero()) {
      EXPECT_FALSE(timeout.has_value())
          << "timeout_ms="
          << (timeout.has_value()
                  ? std::chrono::duration_cast<std::chrono::milliseconds>(*timeout).count()
                  : -1);
      char byte = 'x';
      os_sys_calls_.send(fds_[1], &byte, 1, 0);
      time_system_.advanceTimeWait(next_idle_);
      next_idle_ = std::chrono::milliseconds::zero();
    }
  }

  void onCheck(MonotonicTime /*check_time*/) override {}

private:
  Event::Dispatcher& dispatcher_;
  Event::SimulatedTimeSystem& time_system_;
  Api::OsSysCalls& os_sys_calls_;
  os_fd_t fds_[2]{INVALID_SOCKET, INVALID_SOCKET};
  Event::FileEventPtr file_event_;
  bool registered_{false};
  std::chrono::milliseconds next_idle_{0};
};

AdaptiveWorkerCapacityConfig validConfig() {
  AdaptiveWorkerCapacityConfig config;
  config.mutable_bucket_size()->set_seconds(1);
  config.mutable_refill_rate_adaptation_time()->set_seconds(1);
  config.mutable_target_worker_utilization()->set_value(0.80);
  config.mutable_min_bucket_utilization_for_rate_increase()->set_value(0.05);
  return config;
}

class ConfigTest : public testing::Test {
protected:
  ConfigTest() {
    Server::Configuration::ServerFactoryContextInstance::initialize(&server_context_);
  }

  ~ConfigTest() override { Server::Configuration::ServerFactoryContextInstance::clear(); }

  Event::MockDispatcher dispatcher_;
  Api::ApiPtr api_ = Api::createApiForTest();
  ProtobufMessage::NullValidationVisitorImpl null_validation_visitor_;
  Server::MockOptions options_;
  testing::NiceMock<Runtime::MockLoader> runtime_;
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  Server::Configuration::ResourceMonitorFactoryContextImpl context_{
      dispatcher_, options_, *api_, null_validation_visitor_, runtime_};
};

TEST_F(ConfigTest, RegistrationWorks) {
  auto* factory =
      Registry::FactoryRegistry<Server::Configuration::ResourceMonitorFactory>::getFactory(
          "envoy.resource_monitors.adaptive_worker_capacity");

  ASSERT_NE(factory, nullptr);
  EXPECT_EQ(factory->name(), "envoy.resource_monitors.adaptive_worker_capacity");
}

TEST_F(ConfigTest, CreateMonitorWithValidConfig) {
  auto* factory =
      Registry::FactoryRegistry<Server::Configuration::ResourceMonitorFactory>::getFactory(
          "envoy.resource_monitors.adaptive_worker_capacity");
  ASSERT_NE(factory, nullptr);

  auto config = validConfig();
  EXPECT_CALL(server_context_, threadLocal());
  auto monitor = factory->createResourceMonitor(config, context_);
  ASSERT_TRUE(monitor.ok()) << monitor.status();
  EXPECT_NE(*monitor, nullptr);

  auto* adaptive_monitor = dynamic_cast<AdaptiveWorkerCapacityMonitor*>((*monitor).get());
  EXPECT_NE(adaptive_monitor, nullptr);
}

TEST_F(ConfigTest, FailsWhenServerFactoryContextUnavailable) {
  auto* factory =
      Registry::FactoryRegistry<Server::Configuration::ResourceMonitorFactory>::getFactory(
          "envoy.resource_monitors.adaptive_worker_capacity");
  ASSERT_NE(factory, nullptr);

  Server::Configuration::ServerFactoryContextInstance::clear();
  auto config = validConfig();
  auto monitor = factory->createResourceMonitor(config, context_);
  ASSERT_FALSE(monitor.ok());
  EXPECT_EQ(monitor.status().code(), absl::StatusCode::kInternal);
  EXPECT_THAT(monitor.status().message(),
              testing::HasSubstr("ServerFactoryContext is not available"));
}

TEST_F(ConfigTest, RejectsNaNDoubleFields) {
  auto* factory =
      Registry::FactoryRegistry<Server::Configuration::ResourceMonitorFactory>::getFactory(
          "envoy.resource_monitors.adaptive_worker_capacity");
  ASSERT_NE(factory, nullptr);

  {
    auto config = validConfig();
    config.mutable_target_worker_utilization()->set_value(std::numeric_limits<double>::quiet_NaN());
    auto monitor = factory->createResourceMonitor(config, context_);
    ASSERT_FALSE(monitor.ok());
    EXPECT_EQ(monitor.status().code(), absl::StatusCode::kInvalidArgument);
    EXPECT_THAT(monitor.status().message(), testing::HasSubstr("target_worker_utilization"));
  }

  {
    auto config = validConfig();
    config.mutable_min_bucket_utilization_for_rate_increase()->set_value(
        std::numeric_limits<double>::quiet_NaN());
    auto monitor = factory->createResourceMonitor(config, context_);
    ASSERT_FALSE(monitor.ok());
    EXPECT_EQ(monitor.status().code(), absl::StatusCode::kInvalidArgument);
    EXPECT_THAT(monitor.status().message(),
                testing::HasSubstr("min_bucket_utilization_for_rate_increase"));
  }
}

TEST_F(ConfigTest, ValidationRejectsZeroBucketSize) {
  auto* factory =
      Registry::FactoryRegistry<Server::Configuration::ResourceMonitorFactory>::getFactory(
          "envoy.resource_monitors.adaptive_worker_capacity");
  ASSERT_NE(factory, nullptr);

  auto config = validConfig();
  config.mutable_bucket_size()->Clear();

  EXPECT_THROW_WITH_REGEX((void)factory->createResourceMonitor(config, context_),
                          ProtoValidationException, "Proto constraint validation failed");
}

TEST_F(ConfigTest, ValidationRejectsZeroAdaptationTime) {
  auto* factory =
      Registry::FactoryRegistry<Server::Configuration::ResourceMonitorFactory>::getFactory(
          "envoy.resource_monitors.adaptive_worker_capacity");
  ASSERT_NE(factory, nullptr);

  auto config = validConfig();
  config.mutable_refill_rate_adaptation_time()->Clear();

  EXPECT_THROW_WITH_REGEX((void)factory->createResourceMonitor(config, context_),
                          ProtoValidationException, "Proto constraint validation failed");
}

TEST_F(ConfigTest, ValidationRejectsNegativeDurations) {
  auto* factory =
      Registry::FactoryRegistry<Server::Configuration::ResourceMonitorFactory>::getFactory(
          "envoy.resource_monitors.adaptive_worker_capacity");
  ASSERT_NE(factory, nullptr);

  {
    auto config = validConfig();
    config.mutable_bucket_size()->set_seconds(-1);
    EXPECT_THROW_WITH_REGEX((void)factory->createResourceMonitor(config, context_),
                            ProtoValidationException,
                            "Invalid duration: Expected positive duration");
  }

  {
    auto config = validConfig();
    config.mutable_refill_rate_adaptation_time()->set_seconds(0);
    config.mutable_refill_rate_adaptation_time()->set_nanos(-1);
    EXPECT_THROW_WITH_REGEX((void)factory->createResourceMonitor(config, context_),
                            ProtoValidationException,
                            "Invalid duration: Expected positive duration");
  }
}

TEST_F(ConfigTest, ValidationRejectsZeroOrNegativeTargetWorkerUtilization) {
  auto* factory =
      Registry::FactoryRegistry<Server::Configuration::ResourceMonitorFactory>::getFactory(
          "envoy.resource_monitors.adaptive_worker_capacity");
  ASSERT_NE(factory, nullptr);

  {
    auto config = validConfig();
    config.mutable_target_worker_utilization()->set_value(0.0);
    EXPECT_THROW_WITH_REGEX((void)factory->createResourceMonitor(config, context_),
                            ProtoValidationException, "Proto constraint validation failed");
  }

  {
    auto config = validConfig();
    config.mutable_target_worker_utilization()->set_value(-0.1);
    EXPECT_THROW_WITH_REGEX((void)factory->createResourceMonitor(config, context_),
                            ProtoValidationException, "Proto constraint validation failed");
  }
}

TEST_F(ConfigTest, ValidationRejectsOneOrGreaterTargetWorkerUtilization) {
  auto* factory =
      Registry::FactoryRegistry<Server::Configuration::ResourceMonitorFactory>::getFactory(
          "envoy.resource_monitors.adaptive_worker_capacity");
  ASSERT_NE(factory, nullptr);

  {
    auto config = validConfig();
    config.mutable_target_worker_utilization()->set_value(1.0);
    EXPECT_THROW_WITH_REGEX((void)factory->createResourceMonitor(config, context_),
                            ProtoValidationException, "Proto constraint validation failed");
  }

  {
    auto config = validConfig();
    config.mutable_target_worker_utilization()->set_value(1.1);
    EXPECT_THROW_WITH_REGEX((void)factory->createResourceMonitor(config, context_),
                            ProtoValidationException, "Proto constraint validation failed");
  }
}

TEST_F(ConfigTest, ValidationRejectsInvalidMinBucketUtilizationForRateIncrease) {
  auto* factory =
      Registry::FactoryRegistry<Server::Configuration::ResourceMonitorFactory>::getFactory(
          "envoy.resource_monitors.adaptive_worker_capacity");
  ASSERT_NE(factory, nullptr);

  auto config = validConfig();
  config.mutable_min_bucket_utilization_for_rate_increase()->set_value(-0.01);

  EXPECT_THROW_WITH_REGEX((void)factory->createResourceMonitor(config, context_),
                          ProtoValidationException, "Proto constraint validation failed");
}

TEST_F(ConfigTest, ValidationRejectsGreaterThanOneMinBucketUtilizationForRateIncrease) {
  auto* factory =
      Registry::FactoryRegistry<Server::Configuration::ResourceMonitorFactory>::getFactory(
          "envoy.resource_monitors.adaptive_worker_capacity");
  ASSERT_NE(factory, nullptr);

  auto config = validConfig();
  config.mutable_min_bucket_utilization_for_rate_increase()->set_value(1.01);

  EXPECT_THROW_WITH_REGEX((void)factory->createResourceMonitor(config, context_),
                          ProtoValidationException, "Proto constraint validation failed");
}

TEST_F(ConfigTest, AcceptsValidMinBucketUtilizationBoundaries) {
  auto* factory =
      Registry::FactoryRegistry<Server::Configuration::ResourceMonitorFactory>::getFactory(
          "envoy.resource_monitors.adaptive_worker_capacity");
  ASSERT_NE(factory, nullptr);

  EXPECT_CALL(server_context_, threadLocal()).Times(2);

  for (double boundary : {0.0, 1.0}) {
    auto config = validConfig();
    config.mutable_min_bucket_utilization_for_rate_increase()->set_value(boundary);
    auto monitor = factory->createResourceMonitor(config, context_);
    ASSERT_TRUE(monitor.ok()) << monitor.status();
    EXPECT_NE(*monitor, nullptr);
  }
}

TEST_F(ConfigTest, CreateMonitorAndCallUpdateResourceUsage) {
  Event::Libevent::Global::initialize();
  Event::SimulatedTimeSystem time_system;
  Api::ApiPtr api = Api::createApiForTest(time_system);
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("worker_0");

  ThreadLocal::InstanceImpl tls;
  tls.registerThread(*dispatcher, true);

  Server::Configuration::ResourceMonitorFactoryContextImpl context(
      *dispatcher, options_, *api, null_validation_visitor_, runtime_);

  auto* factory =
      Registry::FactoryRegistry<Server::Configuration::ResourceMonitorFactory>::getFactory(
          "envoy.resource_monitors.adaptive_worker_capacity");
  ASSERT_NE(factory, nullptr);

  auto config = validConfig();
  EXPECT_CALL(server_context_, threadLocal()).WillRepeatedly(testing::ReturnRef(tls));
  auto monitor = factory->createResourceMonitor(config, context);
  ASSERT_TRUE(monitor.ok()) << monitor.status();
  auto resource_monitor = *std::move(monitor);
  ASSERT_NE(resource_monitor, nullptr);

  dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  auto* sync_monitor =
      dynamic_cast<Server::SynchronousFeedbackResourceMonitor*>(resource_monitor.get());
  ASSERT_NE(sync_monitor, nullptr);
  EXPECT_DOUBLE_EQ(0.0, sync_monitor->getResourceUsage().resource_pressure_);

  sync_monitor->onLoadAccepted("test_lsp");
  EXPECT_DOUBLE_EQ(0.0, sync_monitor->getResourceUsage().resource_pressure_);

  MockCallbacks callbacks;
  EXPECT_CALL(callbacks, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                  testing::DoubleEq(0.0))));

  sync_monitor->updateResourceUsage(callbacks);
  dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  tls.shutdownGlobalThreading();
  tls.shutdownThread();
}

TEST_F(ConfigTest, SubSecondNanosDurationsWireMonitorAndTransitionToNormal) {
  Event::Libevent::Global::initialize();
  Event::SimulatedTimeSystem time_system;
  Api::ApiPtr api = Api::createApiForTest(time_system);
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("worker_0");

  ThreadLocal::InstanceImpl tls;
  tls.registerThread(*dispatcher, true);

  Server::Configuration::ResourceMonitorFactoryContextImpl context(
      *dispatcher, options_, *api, null_validation_visitor_, runtime_);

  auto* factory =
      Registry::FactoryRegistry<Server::Configuration::ResourceMonitorFactory>::getFactory(
          "envoy.resource_monitors.adaptive_worker_capacity");
  ASSERT_NE(factory, nullptr);

  // Configure sub-second nanos-only durations: bucket_size = 500ms, adaptation_time = 250ms.
  AdaptiveWorkerCapacityConfig config;
  config.mutable_bucket_size()->set_seconds(0);
  config.mutable_bucket_size()->set_nanos(500000000);
  config.mutable_refill_rate_adaptation_time()->set_seconds(0);
  config.mutable_refill_rate_adaptation_time()->set_nanos(250000000);
  config.mutable_target_worker_utilization()->set_value(0.80);
  config.mutable_min_bucket_utilization_for_rate_increase()->set_value(0.05);

  EXPECT_CALL(server_context_, threadLocal()).WillRepeatedly(testing::ReturnRef(tls));
  auto monitor = factory->createResourceMonitor(config, context);
  ASSERT_TRUE(monitor.ok()) << monitor.status();
  auto resource_monitor = *std::move(monitor);
  auto* sync_monitor =
      dynamic_cast<Server::SynchronousFeedbackResourceMonitor*>(resource_monitor.get());
  ASSERT_NE(sync_monitor, nullptr);

  dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  // Accept 60 tokens in InitializeLimit mode, then advance 1s without epoll idle time so
  // WorkerUtilizationTracker measures utilization = 1.0 (> 0.80 target).
  for (int i = 0; i < 60; ++i) {
    sync_monitor->onLoadAccepted("test_lsp");
  }
  EXPECT_DOUBLE_EQ(0.0, sync_monitor->getResourceUsage().resource_pressure_);
  time_system.advanceTimeWait(std::chrono::seconds(1));

  MockCallbacks callbacks1;
  EXPECT_CALL(callbacks1, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                   testing::DoubleEq(0.0))));
  sync_monitor->updateResourceUsage(callbacks1);
  dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  // Snapped refill_rate = 60.0 tokens/s, max_tokens = 0.5s * 60.0 = 30.0.
  // Consuming 15 tokens leaves 15.0 / 30.0 -> pressure = 0.50.
  for (int i = 0; i < 15; ++i) {
    sync_monitor->onLoadAccepted("test_lsp");
  }
  EXPECT_NEAR(0.50, sync_monitor->getResourceUsage().resource_pressure_, 1e-5);

  // Advance 250ms (1x refill_rate_adaptation_time) with utilization = 1.0 (> 0.80 target).
  // The bucket refills 60.0 * 0.25 = 15.0 tokens back to full capacity, then Normal mode halves
  // refill_rate from 60.0 -> 30.0 tokens/s (max_tokens = 0.5s * 30.0 = 15.0).
  time_system.advanceTimeWait(std::chrono::milliseconds(250));
  MockCallbacks callbacks2;
  EXPECT_CALL(callbacks2, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                   testing::DoubleEq(0.0))));
  sync_monitor->updateResourceUsage(callbacks2);
  dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  // Consuming 6 tokens out of 15.0 max_tokens -> pressure = 6.0 / 15.0 = 0.40.
  for (int i = 0; i < 6; ++i) {
    sync_monitor->onLoadAccepted("test_lsp");
  }
  EXPECT_NEAR(0.40, sync_monitor->getResourceUsage().resource_pressure_, 1e-5);

  tls.shutdownGlobalThreading();
  tls.shutdownThread();
}

TEST_F(ConfigTest, EmptyConfigUsesExpectedDefaults) {
  Event::Libevent::Global::initialize();
  Event::SimulatedTimeSystem time_system;
  Api::ApiPtr api = Api::createApiForTest(time_system);
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("worker_0");

  ThreadLocal::InstanceImpl tls;
  tls.registerThread(*dispatcher, true);

  TestIdleObserver idle_observer(*dispatcher, time_system);
  ASSERT_TRUE(idle_observer.initialize());

  Server::Configuration::ResourceMonitorFactoryContextImpl context(
      *dispatcher, options_, *api, null_validation_visitor_, runtime_);

  auto* factory =
      Registry::FactoryRegistry<Server::Configuration::ResourceMonitorFactory>::getFactory(
          "envoy.resource_monitors.adaptive_worker_capacity");
  ASSERT_NE(factory, nullptr);

  // Empty configuration applies all four defaults:
  // bucket_size = 200ms, refill_rate_adaptation_time = 1s, target_worker_utilization = 0.85,
  // min_bucket_utilization_for_rate_increase = 0.80.
  AdaptiveWorkerCapacityConfig config;
  EXPECT_CALL(server_context_, threadLocal()).WillRepeatedly(testing::ReturnRef(tls));
  auto monitor = factory->createResourceMonitor(config, context);
  ASSERT_TRUE(monitor.ok()) << monitor.status();
  auto resource_monitor = *std::move(monitor);
  auto* sync_monitor =
      dynamic_cast<Server::SynchronousFeedbackResourceMonitor*>(resource_monitor.get());
  ASSERT_NE(sync_monitor, nullptr);

  dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  auto advanceLoopWithUtilization = [&](std::chrono::milliseconds total,
                                        std::chrono::milliseconds idle) {
    if (idle > std::chrono::milliseconds::zero()) {
      // Drain any pending SimulatedTimeSystem alarm callbacks before an untimed idle poll.
      dispatcher->run(Event::Dispatcher::RunType::NonBlock);
      idle_observer.setNextIdle(idle);
      dispatcher->run(Event::Dispatcher::RunType::Block);
    }
    if (total > idle) {
      time_system.advanceTimeWait(total - idle);
    }
  };

  auto runColdPathUpdate = [&]() {
    testing::NiceMock<MockCallbacks> callbacks;
    EXPECT_CALL(callbacks, onSuccess(testing::Field(&Server::ResourceUsage::resource_pressure_,
                                                    testing::DoubleEq(0.0))));
    sync_monitor->updateResourceUsage(callbacks);
    dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  };

  // 1. Default target_worker_utilization = 0.85:
  // At 0.84 utilization (160ms idle / 1000ms total), monitor stays in InitializeLimit (pressure
  // stays 0.0).
  for (int i = 0; i < 100; ++i) {
    sync_monitor->onLoadAccepted("test_lsp");
  }
  advanceLoopWithUtilization(std::chrono::milliseconds(1000), std::chrono::milliseconds(160));
  runColdPathUpdate();
  for (int i = 0; i < 10; ++i) {
    sync_monitor->onLoadAccepted("test_lsp");
  }
  EXPECT_DOUBLE_EQ(0.0, sync_monitor->getResourceUsage().resource_pressure_);

  // At 0.86 utilization (140ms idle / 1000ms total) with 100 total tokens accepted in the window,
  // monitor snaps to Normal at refill_rate = 100.0 tokens/s.
  for (int i = 0; i < 90; ++i) {
    sync_monitor->onLoadAccepted("test_lsp");
  }
  advanceLoopWithUtilization(std::chrono::milliseconds(1000), std::chrono::milliseconds(140));
  runColdPathUpdate();

  // 2. Default bucket_size = 200ms: max_tokens = 0.2s * 100.0 = 20.0.
  // Consuming 10 tokens leaves 10 / 20 -> pressure = 0.50.
  for (int i = 0; i < 10; ++i) {
    sync_monitor->onLoadAccepted("test_lsp");
  }
  EXPECT_NEAR(0.50, sync_monitor->getResourceUsage().resource_pressure_, 1e-5);

  // 3. Default min_bucket_utilization_for_rate_increase = 0.80:
  // Drain remaining 10 tokens (token_count = 0), then refill 12 tokens over 120ms with 60ms idle
  // (worker_util = 0.50 < 0.85, bucket_util ~ 0.7021 < 0.80). Refill rate must not increase.
  for (int i = 0; i < 10; ++i) {
    sync_monitor->onLoadAccepted("test_lsp");
  }
  advanceLoopWithUtilization(std::chrono::milliseconds(120), std::chrono::milliseconds(60));
  runColdPathUpdate();

  // Refill remaining 8 tokens over 80ms idle (bucket_util = 0.20 < 0.80) back to full capacity
  // (20.0) and verify max_tokens is unchanged at 20.0.
  advanceLoopWithUtilization(std::chrono::milliseconds(80), std::chrono::milliseconds(80));
  runColdPathUpdate();
  for (int i = 0; i < 10; ++i) {
    sync_monitor->onLoadAccepted("test_lsp");
  }
  EXPECT_NEAR(0.50, sync_monitor->getResourceUsage().resource_pressure_, 1e-5);

  // 4. Default min_bucket_utilization_for_rate_increase = 0.80 & adaptation_time = 1s:
  // Drain remaining 10 tokens, then run 10x 100ms cycles (30ms idle + 70ms busy while keeping
  // bucket nearly empty -> worker_util = 0.70 < 0.85, normalized_error = 1.0, bucket_util = 0.98
  // > 0.80). Over 1s (1x adaptation_time), refill_rate doubles from 100 -> 200 (max_tokens = 40).
  for (int i = 0; i < 10; ++i) {
    sync_monitor->onLoadAccepted("test_lsp");
  }
  for (int cycle = 0; cycle < 10; ++cycle) {
    dispatcher->run(Event::Dispatcher::RunType::NonBlock);
    idle_observer.setNextIdle(std::chrono::milliseconds(30));
    dispatcher->run(Event::Dispatcher::RunType::Block);
    (void)sync_monitor->getResourceUsage();
    for (int i = 0; i < 3; ++i) {
      sync_monitor->onLoadAccepted("test_lsp");
    }
    for (int step = 0; step < 7; ++step) {
      time_system.advanceTimeWait(std::chrono::milliseconds(10));
      (void)sync_monitor->getResourceUsage();
      sync_monitor->onLoadAccepted("test_lsp");
    }
  }
  runColdPathUpdate();

  // Refill over 200ms idle back to full 40.0 tokens, evaluate usage, then consume 20 tokens ->
  // pressure = 0.50.
  advanceLoopWithUtilization(std::chrono::milliseconds(200), std::chrono::milliseconds(200));
  EXPECT_DOUBLE_EQ(0.0, sync_monitor->getResourceUsage().resource_pressure_);
  for (int i = 0; i < 20; ++i) {
    sync_monitor->onLoadAccepted("test_lsp");
  }
  EXPECT_NEAR(0.50, sync_monitor->getResourceUsage().resource_pressure_, 1e-5);

  tls.shutdownGlobalThreading();
  tls.shutdownThread();
}

TEST_F(ConfigTest, ExplicitZeroMinBucketUtilizationHonored) {
  Event::Libevent::Global::initialize();
  Event::SimulatedTimeSystem time_system;
  Api::ApiPtr api = Api::createApiForTest(time_system);
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("worker_0");

  ThreadLocal::InstanceImpl tls;
  tls.registerThread(*dispatcher, true);

  Server::Configuration::ResourceMonitorFactoryContextImpl context(
      *dispatcher, options_, *api, null_validation_visitor_, runtime_);

  auto* factory =
      Registry::FactoryRegistry<Server::Configuration::ResourceMonitorFactory>::getFactory(
          "envoy.resource_monitors.adaptive_worker_capacity");
  ASSERT_NE(factory, nullptr);

  // Set min_bucket_utilization_for_rate_increase = 0.0 explicitly while leaving all other fields
  // unset (bucket_size = 200ms, adaptation_time = 1s, target = 0.85).
  AdaptiveWorkerCapacityConfig config;
  config.mutable_min_bucket_utilization_for_rate_increase()->set_value(0.0);

  EXPECT_CALL(server_context_, threadLocal()).WillRepeatedly(testing::ReturnRef(tls));
  auto monitor = factory->createResourceMonitor(config, context);
  ASSERT_TRUE(monitor.ok()) << monitor.status();
  auto resource_monitor = *std::move(monitor);
  auto* sync_monitor =
      dynamic_cast<Server::SynchronousFeedbackResourceMonitor*>(resource_monitor.get());
  ASSERT_NE(sync_monitor, nullptr);

  dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  // Snap to Normal at 100.0 tokens/s (max_tokens = 20.0) with utilization = 1.0 (> 0.85).
  for (int i = 0; i < 100; ++i) {
    sync_monitor->onLoadAccepted("test_lsp");
  }
  time_system.advanceTimeWait(std::chrono::seconds(1));
  testing::NiceMock<MockCallbacks> callbacks1;
  sync_monitor->updateResourceUsage(callbacks1);
  dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  // Test with low bucket_util (0.125 < 0.80 default, > 0.0 explicit) and worker_util < 0.85:
  // Consume 10 tokens (half of 20.0 max_tokens), advance 200ms with 200ms idle via Evwatch.
  TestIdleObserver idle_observer(*dispatcher, time_system);
  ASSERT_TRUE(idle_observer.initialize());
  idle_observer.setNextIdle(std::chrono::milliseconds(200));
  for (int i = 0; i < 10; ++i) {
    sync_monitor->onLoadAccepted("test_lsp");
  }
  dispatcher->run(Event::Dispatcher::RunType::Block);

  testing::NiceMock<MockCallbacks> callbacks2;
  sync_monitor->updateResourceUsage(callbacks2);
  dispatcher->run(Event::Dispatcher::RunType::NonBlock);

  // Because explicit 0.0 (not default 0.80) applied, bucket_util = 0.125 > 0.0 scaled refill_rate
  // up by 2^(1.0 * 0.2s / 1.0s) = 2^0.2 (~114.87 t/s, max_tokens ~ 22.974). Accepting 11 tokens
  // yields ~0.4788 (< 0.50 if max_tokens remained 20.0, and well below 11 / 20 = 0.55).
  for (int i = 0; i < 11; ++i) {
    sync_monitor->onLoadAccepted("test_lsp");
  }
  EXPECT_LT(sync_monitor->getResourceUsage().resource_pressure_, 0.50);

  tls.shutdownGlobalThreading();
  tls.shutdownThread();
}

} // namespace
} // namespace AdaptiveWorkerCapacity
} // namespace ResourceMonitors
} // namespace Extensions
} // namespace Envoy
