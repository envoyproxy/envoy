#include <string>

#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/extensions/retry/priority/previous_priorities/v3/previous_priorities_config.pb.h"

#include "test/integration/http_integration.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Retry {
namespace Priority {
namespace {

using ::testing::Ge;
using ::testing::HasSubstr;

class PreviousPrioritiesIntegrationTest : public testing::Test, public HttpIntegrationTest {
public:
  PreviousPrioritiesIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, TestEnvironment::getIpVersionsForTest()[0]) {}
};

// Regression test: an LDS update with an invalid PreviousPrioritiesConfig (update_frequency: 0)
// must be rejected at config load time rather than silently accepted and crashing the worker
// thread via an uncaught EnvoyException on the first matching request.
TEST_F(PreviousPrioritiesIntegrationTest, InvalidConfigRejectedAtLoad) {
  autonomous_upstream_ = true;
  initialize();
  EXPECT_EQ(1, test_server_->counter("listener_manager.lds.update_success")->value());

  ConfigHelper new_config_helper(version_, config_helper_.bootstrap());
  new_config_helper.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* retry_policy = hcm.mutable_route_config()
                                 ->mutable_virtual_hosts(0)
                                 ->mutable_routes(0)
                                 ->mutable_route()
                                 ->mutable_retry_policy();
        retry_policy->set_retry_on("5xx");
        auto* retry_priority = retry_policy->mutable_retry_priority();
        retry_priority->set_name("envoy.retry_priorities.previous_priorities");
        envoy::extensions::retry::priority::previous_priorities::v3::PreviousPrioritiesConfig
            priority_config;
        priority_config.set_update_frequency(0);
        ASSERT_TRUE(retry_priority->mutable_typed_config()->PackFrom(priority_config));
      });
  new_config_helper.setLds("1");

  test_server_->waitForCounter("listener_manager.lds.update_rejected", Ge(1));
  EXPECT_EQ(0, test_server_->counter("listener_manager.listener_in_place_updated")->value());

  // The previously loaded listener must keep serving traffic cleanly. If the invalid retry
  // priority config had been accepted above, sending a request here throws on the worker thread.
  std::string response;
  sendRawHttpAndWaitForResponse(lookupPort("http"),
                                "GET / HTTP/1.1\r\nHost: host\r\nConnection: close\r\n\r\n",
                                &response, false);
  EXPECT_THAT(response, HasSubstr("HTTP/1.1 200 OK\r\n"));
}

} // namespace
} // namespace Priority
} // namespace Retry
} // namespace Extensions
} // namespace Envoy
