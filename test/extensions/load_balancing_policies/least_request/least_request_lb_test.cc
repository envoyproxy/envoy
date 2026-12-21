#include "source/extensions/load_balancing_policies/least_request/config.h"
#include "source/extensions/load_balancing_policies/least_request/least_request_lb.h"

#include "test/extensions/load_balancing_policies/common/load_balancer_impl_base_test.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Upstream {
namespace {

using testing::Return;

class LeastRequestLoadBalancerTest : public LoadBalancerTestBase {
public:
  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest config_;

  LeastRequestLoadBalancer lb_{priority_set_, nullptr, stats_,  runtime_,
                               random_,       50,      config_, simTime()};
};

TEST_P(LeastRequestLoadBalancerTest, NoHosts) { EXPECT_EQ(nullptr, lb_.chooseHost(nullptr).host); }

TEST_P(LeastRequestLoadBalancerTest, SingleHostAndPeek) {
  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80")};
  hostSet().hosts_ = hostSet().healthy_hosts_;
  hostSet().runCallbacks({}, {}); // Trigger callbacks. The added/removed lists are not relevant.

  // Host weight is 1 and peek.
  {
    EXPECT_CALL(random_, random()).WillOnce(Return(0));
    EXPECT_EQ(nullptr, lb_.peekAnotherHost(nullptr));
  }
}

TEST_P(LeastRequestLoadBalancerTest, SingleHost) {
  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80")};
  hostSet().hosts_ = hostSet().healthy_hosts_;
  hostSet().runCallbacks({}, {}); // Trigger callbacks. The added/removed lists are not relevant.

  // Host weight is 1.
  {
    EXPECT_CALL(random_, random()).WillOnce(Return(0)).WillOnce(Return(2)).WillOnce(Return(3));
    EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);
  }

  // Host weight is 100.
  {
    EXPECT_CALL(random_, random()).WillOnce(Return(0)).WillOnce(Return(2)).WillOnce(Return(3));
    EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);
  }

  HostVector empty;
  {
    hostSet().runCallbacks(empty, empty);
    EXPECT_CALL(random_, random()).WillOnce(Return(0)).WillOnce(Return(2)).WillOnce(Return(3));
    EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);
  }

  {
    HostVector remove_hosts;
    remove_hosts.push_back(hostSet().hosts_[0]);
    hostSet().healthy_hosts_.clear();
    hostSet().hosts_.clear();
    hostSet().runCallbacks(empty, remove_hosts);
    EXPECT_CALL(random_, random()).WillOnce(Return(0));
    EXPECT_EQ(nullptr, lb_.chooseHost(nullptr).host);
  }
}

TEST_P(LeastRequestLoadBalancerTest, Normal) {
  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80"),
                              makeTestHost(info_, "tcp://127.0.0.1:81")};
  hostSet().hosts_ = hostSet().healthy_hosts_;
  hostSet().runCallbacks({}, {}); // Trigger callbacks. The added/removed lists are not relevant.

  hostSet().healthy_hosts_[0]->stats().rq_active_.set(1);
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(2);
  EXPECT_CALL(random_, random()).WillOnce(Return(0)).WillOnce(Return(2)).WillOnce(Return(3));
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);

  hostSet().healthy_hosts_[0]->stats().rq_active_.set(2);
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(1);
  EXPECT_CALL(random_, random()).WillOnce(Return(0)).WillOnce(Return(2)).WillOnce(Return(3));
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);
}

TEST_P(LeastRequestLoadBalancerTest, PNC) {
  hostSet().healthy_hosts_ = {
      makeTestHost(info_, "tcp://127.0.0.1:80"), makeTestHost(info_, "tcp://127.0.0.1:81"),
      makeTestHost(info_, "tcp://127.0.0.1:82"), makeTestHost(info_, "tcp://127.0.0.1:83")};
  hostSet().hosts_ = hostSet().healthy_hosts_;
  hostSet().runCallbacks({}, {}); // Trigger callbacks. The added/removed lists are not relevant.

  hostSet().healthy_hosts_[0]->stats().rq_active_.set(4);
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(3);
  hostSet().healthy_hosts_[2]->stats().rq_active_.set(2);
  hostSet().healthy_hosts_[3]->stats().rq_active_.set(1);

  // Creating various load balancer objects with different choice configs.
  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest lr_lb_config;
  lr_lb_config.mutable_choice_count()->set_value(2);
  LeastRequestLoadBalancer lb_2{priority_set_, nullptr, stats_,       runtime_,
                                random_,       50,      lr_lb_config, simTime()};
  lr_lb_config.mutable_choice_count()->set_value(5);
  LeastRequestLoadBalancer lb_5{priority_set_, nullptr, stats_,       runtime_,
                                random_,       50,      lr_lb_config, simTime()};

  // Verify correct number of choices.

  // 0 choices configured should default to P2C.
  EXPECT_CALL(random_, random()).Times(3).WillRepeatedly(Return(0));
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);

  // 2 choices configured results in P2C.
  EXPECT_CALL(random_, random()).Times(3).WillRepeatedly(Return(0));
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);

  // 5 choices configured results in P5C.
  EXPECT_CALL(random_, random()).Times(6).WillRepeatedly(Return(0));
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_5.chooseHost(nullptr).host);

  // Verify correct host chosen in P5C scenario.
  EXPECT_CALL(random_, random())
      .Times(6)
      .WillOnce(Return(0))
      .WillOnce(Return(3))
      .WillOnce(Return(0))
      .WillOnce(Return(3))
      .WillOnce(Return(2))
      .WillOnce(Return(1));
  EXPECT_EQ(hostSet().healthy_hosts_[3], lb_5.chooseHost(nullptr).host);
}

TEST_P(LeastRequestLoadBalancerTest, DefaultSelectionMethod) {
  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest lr_lb_config;
  EXPECT_EQ(lr_lb_config.selection_method(),
            envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest::N_CHOICES);
}

TEST_P(LeastRequestLoadBalancerTest, FullScanOneHostWithLeastRequests) {
  hostSet().healthy_hosts_ = {
      makeTestHost(info_, "tcp://127.0.0.1:80"), makeTestHost(info_, "tcp://127.0.0.1:81"),
      makeTestHost(info_, "tcp://127.0.0.1:82"), makeTestHost(info_, "tcp://127.0.0.1:83"),
      makeTestHost(info_, "tcp://127.0.0.1:84")};
  hostSet().hosts_ = hostSet().healthy_hosts_;
  hostSet().runCallbacks({}, {}); // Trigger callbacks. The added/removed lists are not relevant.

  hostSet().healthy_hosts_[0]->stats().rq_active_.set(4);
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(3);
  hostSet().healthy_hosts_[2]->stats().rq_active_.set(2);
  hostSet().healthy_hosts_[3]->stats().rq_active_.set(1);
  hostSet().healthy_hosts_[4]->stats().rq_active_.set(5);

  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest lr_lb_config;

  // Enable FULL_SCAN on hosts.
  lr_lb_config.set_selection_method(
      envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest::FULL_SCAN);

  LeastRequestLoadBalancer lb{priority_set_, nullptr, stats_,       runtime_,
                              random_,       1,       lr_lb_config, simTime()};

  // With FULL_SCAN we will always choose the host with least number of active requests.
  EXPECT_EQ(hostSet().healthy_hosts_[3], lb.chooseHost(nullptr).host);
}

TEST_P(LeastRequestLoadBalancerTest, FullScanMultipleHostsWithLeastRequests) {
  hostSet().healthy_hosts_ = {
      makeTestHost(info_, "tcp://127.0.0.1:80"), makeTestHost(info_, "tcp://127.0.0.1:81"),
      makeTestHost(info_, "tcp://127.0.0.1:82"), makeTestHost(info_, "tcp://127.0.0.1:83"),
      makeTestHost(info_, "tcp://127.0.0.1:84")};
  hostSet().hosts_ = hostSet().healthy_hosts_;
  hostSet().runCallbacks({}, {}); // Trigger callbacks. The added/removed lists are not relevant.

  hostSet().healthy_hosts_[0]->stats().rq_active_.set(3);
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(3);
  hostSet().healthy_hosts_[2]->stats().rq_active_.set(1);
  hostSet().healthy_hosts_[3]->stats().rq_active_.set(1);
  hostSet().healthy_hosts_[4]->stats().rq_active_.set(1);

  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest lr_lb_config;

  // Enable FULL_SCAN on hosts.
  lr_lb_config.set_selection_method(
      envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest::FULL_SCAN);

  auto random = Random::RandomGeneratorImpl();

  LeastRequestLoadBalancer lb{priority_set_, nullptr, stats_,       runtime_,
                              random,        1,       lr_lb_config, simTime()};

  // Make 1 million selections. Then, check that the selection probability is
  // approximately equal among the 3 hosts tied for least requests.
  // Accept a +/-0.5% deviation from the expected selection probability (33.3..%).
  size_t num_selections = 1000000;
  size_t expected_approx_selections_per_tied_host = num_selections / 3;
  size_t abs_error = 5000;

  size_t host_2_counts = 0;
  size_t host_3_counts = 0;
  size_t host_4_counts = 0;

  for (size_t i = 0; i < num_selections; ++i) {
    auto selected_host = lb.chooseHost(nullptr).host;

    if (selected_host == hostSet().healthy_hosts_[2]) {
      ++host_2_counts;
    } else if (selected_host == hostSet().healthy_hosts_[3]) {
      ++host_3_counts;
    } else if (selected_host == hostSet().healthy_hosts_[4]) {
      ++host_4_counts;
    } else {
      FAIL() << "Must only select hosts with least requests";
    }
  }

  EXPECT_NEAR(expected_approx_selections_per_tied_host, host_2_counts, abs_error);
  EXPECT_NEAR(expected_approx_selections_per_tied_host, host_3_counts, abs_error);
  EXPECT_NEAR(expected_approx_selections_per_tied_host, host_4_counts, abs_error);
}

TEST_P(LeastRequestLoadBalancerTest, WeightImbalance) {
  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80", 1),
                              makeTestHost(info_, "tcp://127.0.0.1:81", 2)};

  hostSet().hosts_ = hostSet().healthy_hosts_;
  hostSet().runCallbacks({}, {}); // Trigger callbacks. The added/removed lists are not relevant.

  EXPECT_CALL(random_, random()).WillRepeatedly(Return(0));

  // We should see 2:1 ratio for hosts[1] to hosts[0].
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);

  // Bringing hosts[1] to an active request should yield a 1:1 ratio.
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(1);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);

  // Settings hosts[0] to an active request and hosts[1] to no active requests should yield a 4:1
  // ratio.
  hostSet().healthy_hosts_[0]->stats().rq_active_.set(1);
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(0);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);
}

// Validate that the load balancer defaults to an active request bias value of 1.0 if the runtime
// value is invalid (less than 0.0).
TEST_P(LeastRequestLoadBalancerTest, WeightImbalanceWithInvalidActiveRequestBias) {
  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest lr_lb_config;
  lr_lb_config.mutable_active_request_bias()->set_runtime_key("ar_bias");
  lr_lb_config.mutable_active_request_bias()->set_default_value(1.0);
  LeastRequestLoadBalancer lb_2{priority_set_, nullptr, stats_,       runtime_,
                                random_,       50,      lr_lb_config, simTime()};

  EXPECT_CALL(runtime_.snapshot_, getDouble("ar_bias", 1.0)).WillRepeatedly(Return(-1.0));

  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80", 1),
                              makeTestHost(info_, "tcp://127.0.0.1:81", 2)};

  hostSet().hosts_ = hostSet().healthy_hosts_;

  // Trigger callbacks. The added/removed lists are not relevant.
  EXPECT_LOG_CONTAINS(
      "warn", "upstream: invalid active request bias supplied (runtime key ar_bias), using 1.0",
      hostSet().runCallbacks({}, {}));

  EXPECT_CALL(random_, random()).WillRepeatedly(Return(0));

  // We should see 2:1 ratio for hosts[1] to hosts[0].
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);

  // Bringing hosts[1] to an active request should yield a 1:1 ratio.
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(1);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);

  // Settings hosts[0] to an active request and hosts[1] to no active requests should yield a 4:1
  // ratio.
  hostSet().healthy_hosts_[0]->stats().rq_active_.set(1);
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(0);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
}

TEST_P(LeastRequestLoadBalancerTest, WeightImbalanceWithCustomActiveRequestBias) {
  // Create a load balancer with a custom active request bias.
  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest lr_lb_config;
  lr_lb_config.mutable_active_request_bias()->set_runtime_key("ar_bias");
  lr_lb_config.mutable_active_request_bias()->set_default_value(1.0);
  LeastRequestLoadBalancer lb_2{priority_set_, nullptr, stats_,       runtime_,
                                random_,       50,      lr_lb_config, simTime()};

  EXPECT_CALL(runtime_.snapshot_, getDouble("ar_bias", 1.0)).WillRepeatedly(Return(0.0));

  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80", 1),
                              makeTestHost(info_, "tcp://127.0.0.1:81", 2)};

  hostSet().hosts_ = hostSet().healthy_hosts_;
  hostSet().runCallbacks({}, {}); // Trigger callbacks. The added/removed lists are not relevant.

  EXPECT_CALL(random_, random()).WillRepeatedly(Return(0));

  // We should see 2:1 ratio for hosts[1] to hosts[0], regardless of the active request count.
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(1);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
}

// Validate that an explicitly configured active request bias is honored even when all host weights
// are equal.
TEST_P(LeastRequestLoadBalancerTest, EqualWeightsWithActiveRequestBias) {
  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest lr_lb_config;
  lr_lb_config.mutable_active_request_bias()->set_runtime_key("ar_bias");
  lr_lb_config.mutable_active_request_bias()->set_default_value(1.0);
  LeastRequestLoadBalancer lb_2{priority_set_, nullptr, stats_,       runtime_,
                                random_,       50,      lr_lb_config, simTime()};

  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80"),
                              makeTestHost(info_, "tcp://127.0.0.1:81")};
  hostSet().hosts_ = hostSet().healthy_hosts_;
  hostSet().runCallbacks({}, {}); // Trigger callbacks. The added/removed lists are not relevant.

  // Effective weights: host[0] = 1 / (1+1) = 0.5, host[1] = 1 / (0+1) = 1.0.
  hostSet().healthy_hosts_[0]->stats().rq_active_.set(1);
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(0);

  // With P2C and random() always returning 0, host[0] would be sampled twice and always picked.
  EXPECT_CALL(random_, random()).WillRepeatedly(Return(0));

  // We should see a 2:1 ratio for hosts[1] to hosts[0].
  size_t host_1_counts = 0;
  for (size_t i = 0; i < 300; ++i) {
    if (lb_2.chooseHost(nullptr).host == hostSet().healthy_hosts_[1]) {
      ++host_1_counts;
    }
  }
  EXPECT_NEAR(200, host_1_counts, 2);
}

// Validate that disabling the runtime guard restores P2C selection when all host weights are equal,
// even if an active request bias is configured.
TEST_P(LeastRequestLoadBalancerTest, EqualWeightsWithActiveRequestBiasRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.least_request_lb_active_request_bias_forces_weighted",
        "false"}});

  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest lr_lb_config;
  lr_lb_config.mutable_active_request_bias()->set_runtime_key("ar_bias");
  lr_lb_config.mutable_active_request_bias()->set_default_value(1.0);
  LeastRequestLoadBalancer lb_2{priority_set_, nullptr, stats_,       runtime_,
                                random_,       50,      lr_lb_config, simTime()};

  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80"),
                              makeTestHost(info_, "tcp://127.0.0.1:81")};
  hostSet().hosts_ = hostSet().healthy_hosts_;
  hostSet().runCallbacks({}, {}); // Trigger callbacks. The added/removed lists are not relevant.

  hostSet().healthy_hosts_[0]->stats().rq_active_.set(1);
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(0);

  // P2C samples host[0] twice, so it is picked despite having more active requests.
  EXPECT_CALL(random_, random()).WillRepeatedly(Return(0));
  for (size_t i = 0; i < 10; ++i) {
    EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  }
}

TEST_P(LeastRequestLoadBalancerTest, WeightImbalanceCallbacks) {
  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80", 1),
                              makeTestHost(info_, "tcp://127.0.0.1:81", 2)};

  hostSet().hosts_ = hostSet().healthy_hosts_;
  hostSet().runCallbacks({}, {}); // Trigger callbacks. The added/removed lists are not relevant.

  EXPECT_CALL(random_, random()).WillRepeatedly(Return(0));

  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);

  // Remove and verify we get other host.
  HostVector empty;
  HostVector hosts_removed;
  hosts_removed.push_back(hostSet().hosts_[1]);
  hostSet().hosts_.erase(hostSet().hosts_.begin() + 1);
  hostSet().healthy_hosts_.erase(hostSet().healthy_hosts_.begin() + 1);
  hostSet().runCallbacks(empty, hosts_removed);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);
}

TEST_P(LeastRequestLoadBalancerTest, SlowStartWithDefaultParams) {
  const auto initial_time = simTime().monotonicTime();
  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest lr_lb_config;
  LeastRequestLoadBalancer lb_2{priority_set_, nullptr, stats_,       runtime_,
                                random_,       50,      lr_lb_config, simTime()};
  const auto slow_start_window =
      EdfLoadBalancerBasePeer::slowStartWindow(static_cast<EdfLoadBalancerBase&>(lb_2));
  EXPECT_EQ(std::chrono::milliseconds(0), slow_start_window);
  const auto latest_host_added_time =
      EdfLoadBalancerBasePeer::latestHostAddedTime(static_cast<EdfLoadBalancerBase&>(lb_2));
  EXPECT_EQ(initial_time, latest_host_added_time);
  const auto slow_start_min_weight_percent =
      EdfLoadBalancerBasePeer::slowStartMinWeightPercent(static_cast<EdfLoadBalancerBase&>(lb_2));
  EXPECT_DOUBLE_EQ(slow_start_min_weight_percent, 0.1);
}

TEST_P(LeastRequestLoadBalancerTest, SlowStartNoWait) {
  const auto initial_time = simTime().monotonicTime();
  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest lr_lb_config;
  lr_lb_config.mutable_slow_start_config()->mutable_slow_start_window()->set_seconds(60);
  lr_lb_config.mutable_active_request_bias()->set_runtime_key("ar_bias");
  lr_lb_config.mutable_active_request_bias()->set_default_value(1.0);
  LeastRequestLoadBalancer lb_2{priority_set_, nullptr, stats_,       runtime_,
                                random_,       50,      lr_lb_config, simTime()};
  simTime().advanceTimeWait(std::chrono::seconds(1));

  // As no healthcheck is configured, hosts would enter slow start immediately.
  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80")};
  hostSet().hosts_ = hostSet().healthy_hosts_;
  hostSet().runCallbacks({}, {});
  // Host1 is 5 secs in slow start, its weight is scaled with max((5/60)^1, 0.1)=0.1 factor.
  simTime().advanceTimeWait(std::chrono::seconds(5));

  auto latest_host_added_time =
      EdfLoadBalancerBasePeer::latestHostAddedTime(static_cast<EdfLoadBalancerBase&>(lb_2));
  EXPECT_EQ(initial_time + std::chrono::milliseconds(1000), latest_host_added_time);

  // Advance time, so that host is no longer in slow start.
  simTime().advanceTimeWait(std::chrono::seconds(56));

  auto host2 = makeTestHost(info_, "tcp://127.0.0.1:90");
  hostSet().healthy_hosts_.push_back(host2);
  hostSet().hosts_ = hostSet().healthy_hosts_;
  HostVector hosts_added;
  hosts_added.push_back(host2);

  hostSet().runCallbacks(hosts_added, {});

  latest_host_added_time =
      EdfLoadBalancerBasePeer::latestHostAddedTime(static_cast<EdfLoadBalancerBase&>(lb_2));
  EXPECT_EQ(initial_time + std::chrono::milliseconds(62000), latest_host_added_time);

  // host2 is 10 secs in slow start, the weight is scaled with time factor max(10/60, 0.1) = 0.16.
  simTime().advanceTimeWait(std::chrono::seconds(10));

  // Recalculate weights.
  hostSet().runCallbacks({}, {});

  hostSet().healthy_hosts_[0]->stats().rq_active_.set(1);
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(0);
  // We expect 3:1 ratio, as host2 is in slow start mode and it's weight is scaled with
  // 0.16 factor and host1 weight with 0.5 factor (due to active request bias).
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);

  // host2 is 40 secs in slow start, the weight is scaled with time factor max(40/60, 0.1) = 0.66.
  simTime().advanceTimeWait(std::chrono::seconds(30));
  // Recalculate weights.
  hostSet().runCallbacks({}, {});

  // We expect 4:3 ratio, as host2 is in slow start mode and it's weight is scaled with
  // 0.66 factor and host1 weight with 0.5 factor.
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
}

TEST_P(LeastRequestLoadBalancerTest, SlowStartWithActiveHC) {
  const auto initial_time = simTime().monotonicTime();
  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest lr_lb_config;
  lr_lb_config.mutable_slow_start_config()->mutable_slow_start_window()->set_seconds(10);
  lr_lb_config.mutable_slow_start_config()->mutable_aggression()->set_runtime_key("aggression");
  lr_lb_config.mutable_slow_start_config()->mutable_aggression()->set_default_value(0.9);
  lr_lb_config.mutable_active_request_bias()->set_runtime_key("ar_bias");
  lr_lb_config.mutable_active_request_bias()->set_default_value(0.9);

  LeastRequestLoadBalancer lb_2{priority_set_, nullptr, stats_,       runtime_,
                                random_,       50,      lr_lb_config, simTime()};

  simTime().advanceTimeWait(std::chrono::seconds(1));
  auto host1 = makeTestHost(info_, "tcp://127.0.0.1:80");
  host1->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);
  host_set_.hosts_ = {host1};
  HostVector hosts_added;
  hosts_added.push_back(host1);
  simTime().advanceTimeWait(std::chrono::seconds(1));
  hostSet().runCallbacks(hosts_added, {});
  auto latest_host_added_time =
      EdfLoadBalancerBasePeer::latestHostAddedTime(static_cast<EdfLoadBalancerBase&>(lb_2));
  EXPECT_EQ(initial_time, latest_host_added_time);
  simTime().advanceTimeWait(std::chrono::seconds(5));

  hosts_added.clear();
  auto host2 = makeTestHost(info_, "tcp://127.0.0.1:90");
  hosts_added.push_back(host2);

  hostSet().healthy_hosts_ = {host1, host2};
  hostSet().hosts_ = hostSet().healthyHosts();
  hostSet().runCallbacks(hosts_added, {});
  latest_host_added_time =
      EdfLoadBalancerBasePeer::latestHostAddedTime(static_cast<EdfLoadBalancerBase&>(lb_2));
  EXPECT_EQ(initial_time + std::chrono::milliseconds(7000), latest_host_added_time);

  simTime().advanceTimeWait(std::chrono::seconds(1));
  host1->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
  host1->setLastHcPassTime(simTime().monotonicTime());
  hostSet().healthy_hosts_ = {host1, host2};

  hostSet().healthy_hosts_[0]->stats().rq_active_.set(1);
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(0);
  hostSet().hosts_ = hostSet().healthyHosts();
  simTime().advanceTimeWait(std::chrono::seconds(7));
  // Trigger callbacks to add host1 to slow start mode.
  hostSet().runCallbacks({}, {});
  // We expect 9:4 ratio, as host1 is 7 sec in slow start mode, its weight is scaled with active
  // request bias and time factor 0.53 * max(pow(0.7, 1.11), 0.1)=0.35. Host2 is 8 seconds in slow
  // start and its weight is scaled with time bias max(pow(0.7, 1.11), 0.1) = 0.78.

  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);

  simTime().advanceTimeWait(std::chrono::seconds(1));
  host2->healthFlagSet(Host::HealthFlag::FAILED_ACTIVE_HC);
  // Trigger callbacks to remove host2 from slow start mode.
  hostSet().runCallbacks({}, {});
  hostSet().healthy_hosts_[0]->stats().rq_active_.set(1);
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(2);

  // We expect 6:5 ratio, as host1 is 8 seconds in slow start, its weight is scaled with active
  // request bias and time factor 0.53 * max(pow(0.8, 1.11), 0.1)=0.41. Host2 is not in slow start
  // and its weight is scaled with active request bias = 0.37.
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);

  EXPECT_CALL(runtime_.snapshot_, getDouble("aggression", 0.9)).WillRepeatedly(Return(1.0));
  EXPECT_CALL(runtime_.snapshot_, getDouble("ar_bias", 0.9)).WillRepeatedly(Return(1.0));
  simTime().advanceTimeWait(std::chrono::seconds(20));
  host2->healthFlagClear(Host::HealthFlag::FAILED_ACTIVE_HC);
  host2->setLastHcPassTime(simTime().monotonicTime());
  hostSet().healthy_hosts_ = {host1, host2};
  hostSet().hosts_ = hostSet().healthyHosts();
  simTime().advanceTimeWait(std::chrono::seconds(5));
  hostSet().healthy_hosts_[0]->stats().rq_active_.dec();
  hostSet().healthy_hosts_[1]->stats().rq_active_.dec();
  hostSet().healthy_hosts_[1]->stats().rq_active_.dec();
  // Trigger callbacks to remove host1 from slow start. Host2 re-enters slow start due to HC pass.
  hostSet().runCallbacks({}, {});
  // We expect 2:1 ratio, as host2 is in slow start mode, its weight is scaled with time factor
  // max(pow(0.5, 1), 0.1)= 0.5. Host1 weight is 1.
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_2.chooseHost(nullptr).host);
}

// A balancer built with slow start starts on an EDF schedule, since its slow start clock starts at
// construction. Once the window ends with no host update, the next pick rebuilds the schedulers and
// least request goes back to its unweighted selection.
TEST_P(LeastRequestLoadBalancerTest, SlowStartWindowEndRestoresUnweightedPick) {
  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest lr_lb_config;
  lr_lb_config.mutable_slow_start_config()->mutable_slow_start_window()->set_seconds(60);
  lr_lb_config.set_selection_method(
      envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest::FULL_SCAN);
  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80"),
                              makeTestHost(info_, "tcp://127.0.0.1:81")};
  hostSet().hosts_ = hostSet().healthy_hosts_;
  LeastRequestLoadBalancer lb_2{priority_set_, nullptr, stats_,       runtime_,
                                random_,       50,      lr_lb_config, simTime()};
  EXPECT_LT(0, EdfLoadBalancerBasePeer::edfSchedulerCount(lb_2));

  simTime().advanceTimeWait(std::chrono::seconds(61));
  hostSet().healthy_hosts_[0]->stats().rq_active_.set(5);

  // A full scan picks the host with fewer active requests every time.
  for (int i = 0; i < 10; ++i) {
    EXPECT_EQ(hostSet().healthy_hosts_[1], lb_2.chooseHost(nullptr).host);
  }
  EXPECT_EQ(0, EdfLoadBalancerBasePeer::edfSchedulerCount(lb_2));
}

// A host added after the rebuild starts a second window, and the first pick after it rebuilds
// again.
TEST_P(LeastRequestLoadBalancerTest, SlowStartSecondWindowEndRebuildsAgain) {
  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest lr_lb_config;
  lr_lb_config.mutable_slow_start_config()->mutable_slow_start_window()->set_seconds(60);
  lr_lb_config.set_selection_method(
      envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest::FULL_SCAN);
  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80"),
                              makeTestHost(info_, "tcp://127.0.0.1:81")};
  hostSet().hosts_ = hostSet().healthy_hosts_;
  LeastRequestLoadBalancer lb_2{priority_set_, nullptr, stats_,       runtime_,
                                random_,       50,      lr_lb_config, simTime()};
  simTime().advanceTimeWait(std::chrono::seconds(61));
  EXPECT_NE(nullptr, lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(0, EdfLoadBalancerBasePeer::edfSchedulerCount(lb_2));

  auto host3 = makeTestHost(info_, "tcp://127.0.0.1:82");
  hostSet().healthy_hosts_.push_back(host3);
  hostSet().hosts_ = hostSet().healthy_hosts_;
  hostSet().runCallbacks({host3}, {});
  EXPECT_LT(0, EdfLoadBalancerBasePeer::edfSchedulerCount(lb_2));

  simTime().advanceTimeWait(std::chrono::seconds(61));
  hostSet().healthy_hosts_[0]->stats().rq_active_.set(5);
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(5);
  for (int i = 0; i < 10; ++i) {
    EXPECT_EQ(host3, lb_2.chooseHost(nullptr).host);
  }
  EXPECT_EQ(0, EdfLoadBalancerBasePeer::edfSchedulerCount(lb_2));
}

// A peek also rebuilds the schedulers once the window has ended. Least request's unweighted peek
// predicts no host, so preconnecting stops as it does for a balancer built without slow start.
TEST_P(LeastRequestLoadBalancerTest, SlowStartWindowEndRebuildsOnPeek) {
  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest lr_lb_config;
  lr_lb_config.mutable_slow_start_config()->mutable_slow_start_window()->set_seconds(60);
  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80"),
                              makeTestHost(info_, "tcp://127.0.0.1:81")};
  hostSet().hosts_ = hostSet().healthy_hosts_;
  LeastRequestLoadBalancer lb_2{priority_set_, nullptr, stats_,       runtime_,
                                random_,       50,      lr_lb_config, simTime()};
  EXPECT_LT(0, EdfLoadBalancerBasePeer::edfSchedulerCount(lb_2));

  EXPECT_NE(nullptr, lb_2.peekAnotherHost(nullptr));

  simTime().advanceTimeWait(std::chrono::seconds(61));
  EXPECT_EQ(nullptr, lb_2.peekAnotherHost(nullptr));
  EXPECT_EQ(0, EdfLoadBalancerBasePeer::edfSchedulerCount(lb_2));
}

// Hosts whose weights differ keep an EDF schedule after the window ends, rebuilt with the full
// weights. Without the rebuild the heavy host takes every one of the first eight picks with the
// seed pinned at 0.
TEST_P(LeastRequestLoadBalancerTest, SlowStartWindowEndKeepsWeightedSchedule) {
  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest lr_lb_config;
  lr_lb_config.mutable_slow_start_config()->mutable_slow_start_window()->set_seconds(60);
  EXPECT_CALL(random_, random()).WillRepeatedly(Return(0));
  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80", 1),
                              makeTestHost(info_, "tcp://127.0.0.1:81", 3)};
  hostSet().hosts_ = hostSet().healthy_hosts_;
  LeastRequestLoadBalancer lb_2{priority_set_, nullptr, stats_,       runtime_,
                                random_,       50,      lr_lb_config, simTime()};
  const size_t schedulers = EdfLoadBalancerBasePeer::edfSchedulerCount(lb_2);
  EXPECT_LT(0, schedulers);

  simTime().advanceTimeWait(std::chrono::seconds(61));
  int light = 0;
  int heavy = 0;
  for (int i = 0; i < 8; ++i) {
    const auto host = lb_2.chooseHost(nullptr).host;
    light += host == hostSet().healthy_hosts_[0] ? 1 : 0;
    heavy += host == hostSet().healthy_hosts_[1] ? 1 : 0;
  }
  EXPECT_GE(light, 1);
  EXPECT_GE(heavy, 5);
  EXPECT_EQ(8, light + heavy);
  EXPECT_EQ(schedulers, EdfLoadBalancerBasePeer::edfSchedulerCount(lb_2));
}

// The guard is read on each pick rather than latched at construction, so turning it off and back
// on reaches a balancer that exists.
TEST_P(LeastRequestLoadBalancerTest, SlowStartWindowEndKeepsEdfWhenGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest lr_lb_config;
  lr_lb_config.mutable_slow_start_config()->mutable_slow_start_window()->set_seconds(60);
  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80"),
                              makeTestHost(info_, "tcp://127.0.0.1:81")};
  hostSet().hosts_ = hostSet().healthy_hosts_;
  LeastRequestLoadBalancer lb_2{priority_set_, nullptr, stats_,       runtime_,
                                random_,       50,      lr_lb_config, simTime()};
  const size_t schedulers = EdfLoadBalancerBasePeer::edfSchedulerCount(lb_2);
  EXPECT_LT(0, schedulers);
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.edf_lb_refresh_after_slow_start", "false"}});

  simTime().advanceTimeWait(std::chrono::seconds(61));
  EXPECT_NE(nullptr, lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(schedulers, EdfLoadBalancerBasePeer::edfSchedulerCount(lb_2));

  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.edf_lb_refresh_after_slow_start", "true"}});
  EXPECT_NE(nullptr, lb_2.chooseHost(nullptr).host);
  EXPECT_EQ(0, EdfLoadBalancerBasePeer::edfSchedulerCount(lb_2));
}

INSTANTIATE_TEST_SUITE_P(PrimaryOrFailoverAndLegacyOrNew, LeastRequestLoadBalancerTest,
                         ::testing::Values(LoadBalancerTestParam{true},
                                           LoadBalancerTestParam{false}));

TEST(TypedLeastRequestLbConfigTest, TypedLeastRequestLbConfig) {
  {
    envoy::config::cluster::v3::Cluster::CommonLbConfig common;
    envoy::config::cluster::v3::Cluster::LeastRequestLbConfig legacy;

    Extensions::LoadBalancingPolicies::LeastRequest::TypedLeastRequestLbConfig typed_config(common,
                                                                                            legacy);

    EXPECT_FALSE(typed_config.lb_config_.has_locality_lb_config());
    EXPECT_FALSE(typed_config.lb_config_.has_slow_start_config());

    EXPECT_FALSE(typed_config.lb_config_.has_choice_count());
    EXPECT_FALSE(typed_config.lb_config_.has_active_request_bias());
  }

  {
    envoy::config::cluster::v3::Cluster::CommonLbConfig common;
    envoy::config::cluster::v3::Cluster::LeastRequestLbConfig legacy;

    legacy.mutable_slow_start_config()->mutable_slow_start_window()->set_seconds(10);
    legacy.mutable_slow_start_config()->mutable_aggression()->set_runtime_key("aggression");
    legacy.mutable_slow_start_config()->mutable_aggression()->set_default_value(2.0);
    legacy.mutable_slow_start_config()->mutable_min_weight_percent()->set_value(0.2);

    legacy.mutable_choice_count()->set_value(233);
    legacy.mutable_active_request_bias()->set_runtime_key("ar_bias");
    legacy.mutable_active_request_bias()->set_default_value(0.5);

    common.mutable_locality_weighted_lb_config();

    Extensions::LoadBalancingPolicies::LeastRequest::TypedLeastRequestLbConfig typed_config(common,
                                                                                            legacy);

    EXPECT_TRUE(typed_config.lb_config_.has_locality_lb_config());
    EXPECT_TRUE(typed_config.lb_config_.has_slow_start_config());

    EXPECT_TRUE(typed_config.lb_config_.locality_lb_config().has_locality_weighted_lb_config());
    EXPECT_FALSE(typed_config.lb_config_.locality_lb_config().has_zone_aware_lb_config());

    EXPECT_TRUE(typed_config.lb_config_.slow_start_config().has_slow_start_window());
    EXPECT_TRUE(typed_config.lb_config_.slow_start_config().has_aggression());
    EXPECT_TRUE(typed_config.lb_config_.slow_start_config().has_min_weight_percent());
    EXPECT_EQ(typed_config.lb_config_.slow_start_config().slow_start_window().seconds(), 10);
    EXPECT_EQ(typed_config.lb_config_.slow_start_config().aggression().runtime_key(), "aggression");
    EXPECT_DOUBLE_EQ(typed_config.lb_config_.slow_start_config().aggression().default_value(), 2.0);
    EXPECT_DOUBLE_EQ(typed_config.lb_config_.slow_start_config().min_weight_percent().value(), 0.2);

    EXPECT_EQ(typed_config.lb_config_.choice_count().value(), 233);
    EXPECT_EQ(typed_config.lb_config_.active_request_bias().runtime_key(), "ar_bias");
    EXPECT_DOUBLE_EQ(typed_config.lb_config_.active_request_bias().default_value(), 0.5);
  }

  {
    envoy::config::cluster::v3::Cluster::CommonLbConfig common;
    envoy::config::cluster::v3::Cluster::LeastRequestLbConfig legacy;

    common.mutable_zone_aware_lb_config()->mutable_min_cluster_size()->set_value(3);
    common.mutable_zone_aware_lb_config()->mutable_routing_enabled()->set_value(23.0);
    common.mutable_zone_aware_lb_config()->set_fail_traffic_on_panic(true);

    Extensions::LoadBalancingPolicies::LeastRequest::TypedLeastRequestLbConfig typed_config(common,
                                                                                            legacy);

    EXPECT_TRUE(typed_config.lb_config_.has_locality_lb_config());
    EXPECT_FALSE(typed_config.lb_config_.has_slow_start_config());
    EXPECT_FALSE(typed_config.lb_config_.locality_lb_config().has_locality_weighted_lb_config());
    EXPECT_TRUE(typed_config.lb_config_.locality_lb_config().has_zone_aware_lb_config());

    const auto& zone_aware_lb_config =
        typed_config.lb_config_.locality_lb_config().zone_aware_lb_config();
    EXPECT_EQ(zone_aware_lb_config.min_cluster_size().value(), 3);
    EXPECT_DOUBLE_EQ(zone_aware_lb_config.routing_enabled().value(), 23.0);
    EXPECT_TRUE(zone_aware_lb_config.fail_traffic_on_panic());
  }
}

TEST(EdfLbCoalesceDisabledTest, FallbackPathExercised) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.coalesce_lb_rebuilds_on_batch_update", "false"}});

  Stats::IsolatedStoreImpl stats_store;
  ClusterLbStatNames stat_names(stats_store.symbolTable());
  ClusterLbStats stats(stat_names, *stats_store.rootScope());
  NiceMock<Runtime::MockLoader> runtime;
  NiceMock<Random::MockRandomGenerator> random;
  NiceMock<MockPrioritySet> priority_set;
  auto info = std::make_shared<NiceMock<MockClusterInfo>>();

  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest config;
  config.mutable_slow_start_config()->mutable_slow_start_window()->set_seconds(60);
  Event::SimulatedTimeSystem time_system;
  LeastRequestLoadBalancer lb(priority_set, nullptr, stats, runtime, random, 50, config,
                              time_system);

  MockHostSet& host_set = *priority_set.getMockHostSet(0);
  host_set.hosts_ = {makeTestHost(info, "tcp://127.0.0.1:80")};
  host_set.healthy_hosts_ = host_set.hosts_;
  host_set.runCallbacks({}, {});

  auto result = lb.chooseHost(nullptr);
  EXPECT_NE(nullptr, result.host);
}

// Exercises the coalescing change in `EdfLoadBalancerBase` where `PriorityUpdateCb` stages dirty
// priorities and `MemberUpdateCb` refreshes each dirty priority's scheduler before reapplying
// slow start. Slow start is configured so the post-flush `recalculateHostsInSlowStart` change
// is also covered.
TEST(EdfLbCoalesceEnabledTest, CoalescedPathExercised) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.coalesce_lb_rebuilds_on_batch_update", "true"}});

  Stats::IsolatedStoreImpl stats_store;
  ClusterLbStatNames stat_names(stats_store.symbolTable());
  ClusterLbStats stats(stat_names, *stats_store.rootScope());
  NiceMock<Runtime::MockLoader> runtime;
  NiceMock<Random::MockRandomGenerator> random;
  NiceMock<MockPrioritySet> priority_set;
  auto info = std::make_shared<NiceMock<MockClusterInfo>>();

  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest config;
  config.mutable_slow_start_config()->mutable_slow_start_window()->set_seconds(60);
  Event::SimulatedTimeSystem time_system;
  LeastRequestLoadBalancer lb(priority_set, nullptr, stats, runtime, random, 50, config,
                              time_system);

  MockHostSet& host_set = *priority_set.getMockHostSet(0);
  host_set.hosts_ = {makeTestHost(info, "tcp://127.0.0.1:80")};
  host_set.healthy_hosts_ = host_set.hosts_;
  host_set.runCallbacks(host_set.hosts_, {});

  auto result = lb.chooseHost(nullptr);
  EXPECT_NE(nullptr, result.host);
}

TEST_P(LeastRequestLoadBalancerTest, PendingIgnoredByDefault) {
  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80"),
                              makeTestHost(info_, "tcp://127.0.0.1:81")};
  hostSet().hosts_ = hostSet().healthy_hosts_;
  hostSet().runCallbacks({}, {});

  hostSet().healthy_hosts_[0]->stats().rq_active_.set(1);
  hostSet().healthy_hosts_[0]->stats().rq_pending_active_.set(100);
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(2);
  EXPECT_CALL(random_, random()).WillOnce(Return(0)).WillOnce(Return(0)).WillOnce(Return(1));
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);
}

TEST_P(LeastRequestLoadBalancerTest, PendingCountedFullScan) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.least_request_lb_count_pending_requests", "true"}});

  envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest lr_lb_config;
  lr_lb_config.set_selection_method(
      envoy::extensions::load_balancing_policies::least_request::v3::LeastRequest::FULL_SCAN);
  LeastRequestLoadBalancer lb{priority_set_, nullptr, stats_,       runtime_,
                              random_,       50,      lr_lb_config, simTime()};

  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80"),
                              makeTestHost(info_, "tcp://127.0.0.1:81")};
  hostSet().hosts_ = hostSet().healthy_hosts_;
  hostSet().runCallbacks({}, {});

  hostSet().healthy_hosts_[0]->stats().rq_active_.set(0);
  hostSet().healthy_hosts_[0]->stats().rq_pending_active_.set(5);
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(2);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb.chooseHost(nullptr).host);
}

TEST_P(LeastRequestLoadBalancerTest, PendingCountedNChoices) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.least_request_lb_count_pending_requests", "true"}});

  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80"),
                              makeTestHost(info_, "tcp://127.0.0.1:81")};
  hostSet().hosts_ = hostSet().healthy_hosts_;
  hostSet().runCallbacks({}, {});

  hostSet().healthy_hosts_[0]->stats().rq_active_.set(0);
  hostSet().healthy_hosts_[0]->stats().rq_pending_active_.set(5);
  hostSet().healthy_hosts_[1]->stats().rq_active_.set(2);
  EXPECT_CALL(random_, random()).WillOnce(Return(0)).WillOnce(Return(0)).WillOnce(Return(1));
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);
}

TEST_P(LeastRequestLoadBalancerTest, PendingCountedWeighted) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.least_request_lb_count_pending_requests", "true"}});

  hostSet().healthy_hosts_ = {makeTestHost(info_, "tcp://127.0.0.1:80", 1),
                              makeTestHost(info_, "tcp://127.0.0.1:81", 2)};
  hostSet().hosts_ = hostSet().healthy_hosts_;
  hostSet().runCallbacks({}, {});

  hostSet().healthy_hosts_[1]->stats().rq_pending_active_.set(3);

  EXPECT_CALL(random_, random()).WillRepeatedly(Return(0));

  // Effective weights: host[0] = 1 / (0+1) = 1.0, host[1] = 2 / (3+1) = 0.5.
  // host[0] dominates the EDF schedule 2:1.
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[1], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);
  EXPECT_EQ(hostSet().healthy_hosts_[0], lb_.chooseHost(nullptr).host);
}

} // namespace
} // namespace Upstream
} // namespace Envoy
