#include "envoy/config/on_demand_discovery.h"

#include "source/common/http/route_config_update_requster.h"

#include "test/mocks/event/mocks.h"
#include "test/mocks/router/mocks.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Http {
namespace {

using testing::_;
using testing::NiceMock;
using testing::Return;

class TestRouteCache : public RouteCache {
public:
  bool hasCachedRoute() const override { return false; }
  void refreshCachedRoute() override {}
};

class RdsRouteConfigUpdateRequesterTest : public testing::Test {
protected:
  RdsRouteConfigUpdateRequesterTest() : requester_(&provider_) {
    ON_CALL(*route_config_, usesVhds()).WillByDefault(Return(true));
  }

  void requestUpdate(RequestHeaderMap& headers, bool& updated,
                     std::optional<std::chrono::milliseconds> timeout = std::nullopt) {
    auto callback =
        std::make_shared<RouteConfigUpdatedCallback>([&updated](bool value) { updated = value; });
    requester_.requestRouteConfigUpdate(
        route_cache_, callback, std::make_optional<Router::ConfigConstSharedPtr>(route_config_),
        dispatcher_, headers, timeout);
  }

  NiceMock<Router::MockRouteConfigProvider> provider_;
  RdsRouteConfigUpdateRequester requester_;
  std::shared_ptr<NiceMock<Router::MockConfig>> route_config_{
      std::make_shared<NiceMock<Router::MockConfig>>()};
  NiceMock<Event::MockDispatcher> dispatcher_;
  TestRouteCache route_cache_;
};

// The timeout of the request is handed over to the provider, which shares it between the requests
// for the same virtual host.
// The result is a discovery status, which also converts to and from the bool of whether it was
// found.
TEST(RouteConfigUpdateResultTest, StatusAndBoolConversions) {
  using Status = Config::OnDemandDiscoveryStatus;
  EXPECT_EQ(Status::Available, RouteConfigUpdateResult(true).status_);
  EXPECT_EQ(Status::Missing, RouteConfigUpdateResult(false).status_);
  EXPECT_EQ(Status::Timeout, RouteConfigUpdateResult::timedOut().status_);
  EXPECT_TRUE(RouteConfigUpdateResult(Status::Available));
  EXPECT_FALSE(RouteConfigUpdateResult(Status::Missing));
  EXPECT_FALSE(RouteConfigUpdateResult(Status::Timeout));
  EXPECT_TRUE(RouteConfigUpdateResult(Status::Available).found());
  EXPECT_TRUE(RouteConfigUpdateResult::timedOut().isTimedOut());
  EXPECT_FALSE(RouteConfigUpdateResult(false).isTimedOut());
}

TEST_F(RdsRouteConfigUpdateRequesterTest, VhdsUpdatePassesTheTimeout) {
  EXPECT_CALL(provider_, requestVirtualHostsUpdate("some.host", _, _,
                                                   std::optional<std::chrono::milliseconds>(
                                                       std::chrono::milliseconds(250))));

  bool updated = false;
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "some.host"}};
  requestUpdate(headers, updated, std::chrono::milliseconds(250));
}

TEST_F(RdsRouteConfigUpdateRequesterTest, VhdsUpdateWithHost) {
  EXPECT_CALL(provider_, requestVirtualHostsUpdate("some.host", _, _, _));

  bool updated = false;
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "Some.Host"}};
  requestUpdate(headers, updated);
}

// A request whose :authority header was removed or emptied by a filter must not crash the VHDS
// on-demand update path; the filter chain continues without an update.
TEST_F(RdsRouteConfigUpdateRequesterTest, VhdsUpdateWithoutHostContinuesFilterChain) {
  EXPECT_CALL(provider_, requestVirtualHostsUpdate(_, _, _, _)).Times(0);

  bool updated = true;
  TestRequestHeaderMapImpl missing_host{{":method", "GET"}, {":path", "/"}};
  requestUpdate(missing_host, updated);
  EXPECT_FALSE(updated);

  updated = true;
  TestRequestHeaderMapImpl empty_host{{":method", "GET"}, {":path", "/"}, {":authority", ""}};
  requestUpdate(empty_host, updated);
  EXPECT_FALSE(updated);
}

} // namespace
} // namespace Http
} // namespace Envoy
