#include <functional>
#include <limits>
#include <vector>

#include "envoy/extensions/resource_monitors/adaptive_worker_capacity/v3/adaptive_worker_capacity.pb.h"
#include "envoy/extensions/resource_monitors/adaptive_worker_capacity/v3/adaptive_worker_capacity.pb.validate.h"
#include "envoy/registry/registry.h"
#include "envoy/server/factory_context.h"
#include "envoy/server/resource_monitor.h"
#include "envoy/server/resource_monitor_config.h"

#include "source/common/protobuf/message_validator_impl.h"
#include "source/extensions/resource_monitors/adaptive_worker_capacity/adaptive_worker_capacity_monitor.h"
#include "source/extensions/resource_monitors/adaptive_worker_capacity/config.h"
#include "source/server/resource_monitor_config_impl.h"

#include "test/mocks/event/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/server/options.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/utility.h"

#include "absl/status/status.h"
#include "absl/time/time.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace ResourceMonitors {
namespace AdaptiveWorkerCapacity {
namespace {

using envoy::extensions::resource_monitors::adaptive_worker_capacity::v3::
    AdaptiveWorkerCapacityConfig;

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

  static Server::Configuration::ResourceMonitorFactory* getFactory() {
    auto* factory =
        Registry::FactoryRegistry<Server::Configuration::ResourceMonitorFactory>::getFactory(
            "envoy.resource_monitors.adaptive_worker_capacity");
    EXPECT_NE(factory, nullptr);
    return factory;
  }

  Event::MockDispatcher dispatcher_;
  Api::ApiPtr api_ = Api::createApiForTest();
  Server::MockOptions options_;
  testing::NiceMock<Runtime::MockLoader> runtime_;
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  Server::Configuration::ResourceMonitorFactoryContextImpl context_{
      dispatcher_, options_, *api_, ProtobufMessage::getStrictValidationVisitor(), runtime_};
};

TEST_F(ConfigTest, RegistrationWorks) {
  auto* factory = getFactory();
  ASSERT_NE(factory, nullptr);
  EXPECT_EQ(factory->name(), "envoy.resource_monitors.adaptive_worker_capacity");
}

TEST_F(ConfigTest, CreateMonitorWithEmptyConfigUsesDefaults) {
  auto* factory = getFactory();
  ASSERT_NE(factory, nullptr);

  auto empty_config = factory->createEmptyConfigProto();
  ASSERT_NE(empty_config, nullptr);
  EXPECT_NE(dynamic_cast<AdaptiveWorkerCapacityConfig*>(empty_config.get()), nullptr);

  EXPECT_CALL(server_context_, threadLocal());
  auto monitor = factory->createResourceMonitor(*empty_config, context_);
  ASSERT_TRUE(monitor.ok()) << monitor.status();
  ASSERT_NE(*monitor, nullptr);

  EXPECT_NE(dynamic_cast<AdaptiveWorkerCapacityMonitor*>((*monitor).get()), nullptr);
}

TEST_F(ConfigTest, CreateMonitorWithValidConfig) {
  auto* factory = getFactory();
  ASSERT_NE(factory, nullptr);

  auto config = validConfig();
  EXPECT_CALL(server_context_, threadLocal());
  auto monitor = factory->createResourceMonitor(config, context_);
  ASSERT_TRUE(monitor.ok()) << monitor.status();
  ASSERT_NE(*monitor, nullptr);

  EXPECT_NE(dynamic_cast<AdaptiveWorkerCapacityMonitor*>((*monitor).get()), nullptr);
  EXPECT_NE(dynamic_cast<Server::SynchronousFeedbackResourceMonitor*>((*monitor).get()), nullptr);
}

TEST_F(ConfigTest, FailsWhenServerFactoryContextUnavailable) {
  auto* factory = getFactory();
  ASSERT_NE(factory, nullptr);

  Server::Configuration::ServerFactoryContextInstance::clear();
  auto monitor = factory->createResourceMonitor(validConfig(), context_);
  ASSERT_FALSE(monitor.ok());
  EXPECT_EQ(monitor.status().code(), absl::StatusCode::kInternal);
  EXPECT_THAT(monitor.status().message(),
              testing::HasSubstr("ServerFactoryContext is not available"));
}

TEST_F(ConfigTest, ParseConfigAppliesDefaultsForEmptyConfig) {
  const auto parsed = parseAdaptiveWorkerCapacityConfig(AdaptiveWorkerCapacityConfig{});
  ASSERT_TRUE(parsed.ok()) << parsed.status();
  EXPECT_EQ(parsed->bucket_size, absl::Milliseconds(200));
  EXPECT_EQ(parsed->controller_options.refill_rate_adaptation_time, absl::Seconds(1));
  EXPECT_DOUBLE_EQ(parsed->controller_options.target_worker_utilization, 0.85);
  EXPECT_DOUBLE_EQ(parsed->controller_options.min_bucket_utilization_for_rate_increase, 0.80);
}

TEST_F(ConfigTest, ParseConfigPreservesExplicitValuesZeroAndSubSecondNanos) {
  AdaptiveWorkerCapacityConfig explicit_config;
  explicit_config.mutable_bucket_size()->set_nanos(500000000);
  explicit_config.mutable_refill_rate_adaptation_time()->set_nanos(250000000);
  explicit_config.mutable_target_worker_utilization()->set_value(0.75);
  explicit_config.mutable_min_bucket_utilization_for_rate_increase()->set_value(0.10);

  const auto parsed = parseAdaptiveWorkerCapacityConfig(explicit_config);
  ASSERT_TRUE(parsed.ok()) << parsed.status();
  EXPECT_EQ(parsed->bucket_size, absl::Milliseconds(500));
  EXPECT_EQ(parsed->controller_options.refill_rate_adaptation_time, absl::Milliseconds(250));
  EXPECT_DOUBLE_EQ(parsed->controller_options.target_worker_utilization, 0.75);
  EXPECT_DOUBLE_EQ(parsed->controller_options.min_bucket_utilization_for_rate_increase, 0.10);

  // Explicit combined non-zero seconds + nanos durations must add both components.
  AdaptiveWorkerCapacityConfig combined_duration_config;
  combined_duration_config.mutable_bucket_size()->set_seconds(2);
  combined_duration_config.mutable_bucket_size()->set_nanos(500000000);
  combined_duration_config.mutable_refill_rate_adaptation_time()->set_seconds(3);
  combined_duration_config.mutable_refill_rate_adaptation_time()->set_nanos(250000000);
  const auto parsed_combined = parseAdaptiveWorkerCapacityConfig(combined_duration_config);
  ASSERT_TRUE(parsed_combined.ok()) << parsed_combined.status();
  EXPECT_EQ(parsed_combined->bucket_size, absl::Milliseconds(2500));
  EXPECT_EQ(parsed_combined->controller_options.refill_rate_adaptation_time,
            absl::Milliseconds(3250));

  // Explicit 0.0 must be preserved instead of falling back to the 0.80 default.
  AdaptiveWorkerCapacityConfig zero_min_bucket_config;
  zero_min_bucket_config.mutable_min_bucket_utilization_for_rate_increase()->set_value(0.0);
  const auto parsed_zero = parseAdaptiveWorkerCapacityConfig(zero_min_bucket_config);
  ASSERT_TRUE(parsed_zero.ok()) << parsed_zero.status();
  EXPECT_EQ(parsed_zero->bucket_size, absl::Milliseconds(200));
  EXPECT_EQ(parsed_zero->controller_options.refill_rate_adaptation_time, absl::Seconds(1));
  EXPECT_DOUBLE_EQ(parsed_zero->controller_options.target_worker_utilization, 0.85);
  EXPECT_DOUBLE_EQ(parsed_zero->controller_options.min_bucket_utilization_for_rate_increase, 0.0);
}

TEST_F(ConfigTest, RejectsNaNDoubleFields) {
  auto* factory = getFactory();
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

TEST_F(ConfigTest, ValidationRejectsInvalidConfigs) {
  auto* factory = getFactory();
  ASSERT_NE(factory, nullptr);

  struct InvalidCase {
    const char* name;
    std::function<void(AdaptiveWorkerCapacityConfig&)> mutate;
    const char* expected_error;
  };

  const std::vector<InvalidCase> cases = {
      {"zero_bucket_size", [](auto& c) { c.mutable_bucket_size()->Clear(); },
       "Proto constraint validation failed"},
      {"negative_bucket_size", [](auto& c) { c.mutable_bucket_size()->set_seconds(-1); },
       "Invalid duration: Expected positive duration"},
      {"zero_adaptation_time", [](auto& c) { c.mutable_refill_rate_adaptation_time()->Clear(); },
       "Proto constraint validation failed"},
      {"negative_adaptation_time",
       [](auto& c) {
         c.mutable_refill_rate_adaptation_time()->set_seconds(0);
         c.mutable_refill_rate_adaptation_time()->set_nanos(-1);
       },
       "Invalid duration: Expected positive duration"},
      {"zero_target_utilization",
       [](auto& c) { c.mutable_target_worker_utilization()->set_value(0.0); },
       "Proto constraint validation failed"},
      {"negative_target_utilization",
       [](auto& c) { c.mutable_target_worker_utilization()->set_value(-0.1); },
       "Proto constraint validation failed"},
      {"one_target_utilization",
       [](auto& c) { c.mutable_target_worker_utilization()->set_value(1.0); },
       "Proto constraint validation failed"},
      {"above_one_target_utilization",
       [](auto& c) { c.mutable_target_worker_utilization()->set_value(1.1); },
       "Proto constraint validation failed"},
      {"negative_min_bucket_utilization",
       [](auto& c) { c.mutable_min_bucket_utilization_for_rate_increase()->set_value(-0.01); },
       "Proto constraint validation failed"},
      {"above_one_min_bucket_utilization",
       [](auto& c) { c.mutable_min_bucket_utilization_for_rate_increase()->set_value(1.01); },
       "Proto constraint validation failed"},
  };

  for (const auto& test_case : cases) {
    SCOPED_TRACE(test_case.name);
    auto config = validConfig();
    test_case.mutate(config);
    EXPECT_THROW_WITH_REGEX((void)factory->createResourceMonitor(config, context_),
                            ProtoValidationException, test_case.expected_error);
  }
}

TEST_F(ConfigTest, AcceptsValidMinBucketUtilizationBoundaries) {
  auto* factory = getFactory();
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

} // namespace
} // namespace AdaptiveWorkerCapacity
} // namespace ResourceMonitors
} // namespace Extensions
} // namespace Envoy
