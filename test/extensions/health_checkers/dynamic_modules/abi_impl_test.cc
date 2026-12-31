#include <memory>
#include <optional>

#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/health_checkers/dynamic_modules/health_checker.h"

#include "test/mocks/event/mocks.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace HealthCheckers {
namespace DynamicModules {
namespace {

// The strong ABI callbacks must be safe no-ops when given a null Envoy pointer / output.
TEST(DynamicModuleHealthCheckerAbiImplTest, NullArgumentsAreSafe) {
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_health_checker_scheduler_new(nullptr));
  // No crash for a null scheduler.
  envoy_dynamic_module_callback_health_checker_scheduler_report(
      nullptr, envoy_dynamic_module_type_host_health_Healthy);
  envoy_dynamic_module_callback_health_checker_scheduler_delete(nullptr);

  envoy_dynamic_module_type_envoy_buffer buf{};
  EXPECT_FALSE(envoy_dynamic_module_callback_health_checker_get_host_address(nullptr, &buf));
  // Null output is rejected before the session pointer is touched.
  EXPECT_FALSE(envoy_dynamic_module_callback_health_checker_get_host_address(
      reinterpret_cast<envoy_dynamic_module_type_health_checker_session_envoy_ptr>(0x1), nullptr));

  envoy_dynamic_module_type_module_buffer ns{"envoy.lb", 8};
  envoy_dynamic_module_type_module_buffer key{"k", 1};
  double num = 0;
  bool flag = false;
  const auto fake_session =
      reinterpret_cast<envoy_dynamic_module_type_health_checker_session_envoy_ptr>(0x1);
  EXPECT_FALSE(envoy_dynamic_module_callback_health_checker_get_host_metadata_string(nullptr, ns,
                                                                                     key, &buf));
  EXPECT_FALSE(envoy_dynamic_module_callback_health_checker_get_host_metadata_number(nullptr, ns,
                                                                                     key, &num));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_health_checker_get_host_metadata_bool(nullptr, ns, key, &flag));
  // A null output buffer is rejected before the session pointer is touched.
  EXPECT_FALSE(envoy_dynamic_module_callback_health_checker_get_host_metadata_string(
      fake_session, ns, key, nullptr));
  EXPECT_FALSE(envoy_dynamic_module_callback_health_checker_get_host_metadata_number(
      fake_session, ns, key, nullptr));
  EXPECT_FALSE(envoy_dynamic_module_callback_health_checker_get_host_metadata_bool(fake_session, ns,
                                                                                   key, nullptr));
  EXPECT_EQ(envoy_dynamic_module_type_host_health_Unhealthy,
            envoy_dynamic_module_callback_health_checker_get_host_health(nullptr));
  // set_health_metadata rejects a null session, and an empty, null or reserved key, before the
  // session pointer is touched.
  const envoy_dynamic_module_type_module_buffer value{"v", 1};
  EXPECT_FALSE(
      envoy_dynamic_module_callback_health_checker_set_health_metadata(nullptr, key, value));
  EXPECT_FALSE(envoy_dynamic_module_callback_health_checker_set_health_metadata(
      fake_session, {nullptr, 0}, value));
  EXPECT_FALSE(envoy_dynamic_module_callback_health_checker_set_health_metadata(fake_session,
                                                                                {"k", 0}, value));
  EXPECT_FALSE(envoy_dynamic_module_callback_health_checker_set_health_metadata(
      fake_session, {"http_status_code", 16}, value));
  EXPECT_FALSE(envoy_dynamic_module_callback_health_checker_set_health_metadata(fake_session, key,
                                                                                {nullptr, 1}));
}

struct StubReceiver : public HealthCheckResultReceiver {
  void reportResult(envoy_dynamic_module_type_host_health reported) override { health = reported; }
  std::optional<envoy_dynamic_module_type_host_health> health;
};

// A module can keep its scheduler after the session is torn down. A report made then is not posted,
// since the dispatcher may be gone.
TEST(DynamicModuleHealthCheckerAbiImplTest, ReportAfterTeardownIsNotPosted) {
  testing::StrictMock<Event::MockDispatcher> dispatcher;
  StubReceiver receiver;
  auto forwarder = std::make_shared<HealthCheckResultForwarder>(receiver);
  auto target = std::make_shared<DynamicModuleHealthCheckerSchedulerTarget>();
  target->initialize(dispatcher, forwarder);
  auto* scheduler = new DynamicModuleHealthCheckerScheduler(target);

  Event::PostCb posted;
  EXPECT_CALL(dispatcher, post(testing::_)).WillOnce([&](Event::PostCb callback) {
    posted = std::move(callback);
  });
  envoy_dynamic_module_callback_health_checker_scheduler_report(
      scheduler, envoy_dynamic_module_type_host_health_Degraded);
  posted();
  EXPECT_EQ(envoy_dynamic_module_type_host_health_Degraded, receiver.health);

  target->clear();
  envoy_dynamic_module_callback_health_checker_scheduler_report(
      scheduler, envoy_dynamic_module_type_host_health_Unhealthy);
  EXPECT_EQ(envoy_dynamic_module_type_host_health_Degraded, receiver.health);
  envoy_dynamic_module_callback_health_checker_scheduler_delete(scheduler);
}

} // namespace
} // namespace DynamicModules
} // namespace HealthCheckers
} // namespace Extensions
} // namespace Envoy
