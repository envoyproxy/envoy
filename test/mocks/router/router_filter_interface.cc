#include "test/mocks/router/router_filter_interface.h"

using testing::AnyNumber;
using testing::Return;
using testing::ReturnRef;

namespace Envoy {
namespace Router {

MockRouterFilterInterface::MockRouterFilterInterface() : pool_(*symbol_table_) {
  const std::string stats_prefix = "prefix.";
  auto extra_context = Server::Configuration::ExtraFactoryContext::create(context_, stats_prefix);
  config_ = *FilterConfig::create(context_.server_factory_context_, extra_context,
                                  ShadowWriterPtr(new MockShadowWriter()), router_proto);
  auto cluster_info = new NiceMock<Upstream::MockClusterInfo>();
  cluster_info->timeout_budget_stats_ = nullptr;
  ON_CALL(*cluster_info, timeoutBudgetStats()).WillByDefault(Return(std::nullopt));
  cluster_info_.reset(cluster_info);
  ON_CALL(*this, callbacks()).WillByDefault(Return(&callbacks_));
  ON_CALL(*this, config()).WillByDefault(ReturnRef(*config_));
  ON_CALL(*this, cluster()).WillByDefault(Return(cluster_info_));
  // Match the default of RouterFilterInterface. A mock would otherwise return false.
  ON_CALL(*this, routeUpstreamLocalReplyThroughFilterChain()).WillByDefault(Return(true));
  EXPECT_CALL(callbacks_.dispatcher_, pushTrackedObject(_)).Times(AnyNumber());
  EXPECT_CALL(callbacks_.dispatcher_, popTrackedObject(_)).Times(AnyNumber());
  ON_CALL(callbacks_, connection())
      .WillByDefault(Return(OptRef<const Network::Connection>{client_connection_}));
  callbacks_.route_->route_entry_.connect_config_.emplace(RouteEntry::ConnectConfig());
}

MockRouterFilterInterface::~MockRouterFilterInterface() = default;

} // namespace Router
} // namespace Envoy
