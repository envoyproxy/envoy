#include <chrono>
#include <initializer_list>
#include <limits>
#include <vector>

#include "envoy/config/overload/v3/overload.pb.h"
#include "envoy/event/scaled_range_timer_manager.h"
#include "envoy/server/overload/overload_manager.h"
#include "envoy/server/overload/thread_local_overload_state.h"
#include "envoy/server/resource_monitor.h"
#include "envoy/server/resource_monitor_config.h"

#include "source/common/stats/isolated_store_impl.h"
#include "source/extensions/resource_monitors/common/factory_base.h"
#include "source/server/null_overload_manager.h"
#include "source/server/overload_manager_impl.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/mocks/common.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/protobuf/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/server/options.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/test_common/registry.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::AllOf;
using testing::AnyNumber;
using testing::ByMove;
using testing::DoAll;
using testing::FloatNear;
using testing::Invoke;
using testing::IsNull;
using testing::NiceMock;
using testing::NotNull;
using testing::Pointee;
using testing::Property;
using testing::Return;
using testing::SaveArg;
using testing::StrictMock;
using testing::UnorderedElementsAreArray;

namespace Envoy {
namespace Server {
namespace {

using TimerType = Event::ScaledTimerType;

class MockSynchronousFeedbackResourceMonitor : public SynchronousFeedbackResourceMonitor {
public:
  MOCK_METHOD(ResourceUsage, getResourceUsage, (), (override));
  MOCK_METHOD(void, onLoadAccepted, (absl::string_view), (override));
};

class FakeResourceMonitor : public ResourceMonitor {
public:
  FakeResourceMonitor(Event::Dispatcher& dispatcher) : dispatcher_(dispatcher), response_(0.0) {}

  void setPressure(double pressure) { response_ = pressure; }

  void setError() { response_ = absl::InternalError("fake_error"); }

  void setUpdateAsync(bool new_update_async) {
    callbacks_.reset();
    update_async_ = new_update_async;
  }

  void updateResourceUsage(ResourceUpdateCallbacks& callbacks) override {
    if (update_async_) {
      callbacks_.emplace(callbacks);
    } else {
      publishUpdate(callbacks);
    }
  }

  void publishUpdate() {
    if (update_async_) {
      ASSERT(callbacks_.has_value());
      publishUpdate(*callbacks_);
      callbacks_.reset();
    }
  }

private:
  void publishUpdate(ResourceUpdateCallbacks& callbacks) {
    if (absl::holds_alternative<double>(response_)) {
      Server::ResourceUsage usage;
      usage.resource_pressure_ = absl::get<double>(response_);
      dispatcher_.post([&, usage]() { callbacks.onSuccess(usage); });
    } else {
      absl::Status& error = absl::get<absl::Status>(response_);
      dispatcher_.post([&, error]() { callbacks.onFailure(error); });
    }
  }

  Event::Dispatcher& dispatcher_;
  absl::variant<double, absl::Status> response_;
  bool update_async_ = false;
  OptRef<ResourceUpdateCallbacks> callbacks_;
};

class FakeProactiveResourceMonitor : public ProactiveResourceMonitor {
public:
  FakeProactiveResourceMonitor(uint64_t max) : max_(max), current_(0) {};

  bool tryAllocateResource(int64_t increment) override {
    int64_t new_val = (current_ += increment);
    if (new_val > static_cast<int64_t>(max_) || new_val < 0) {
      current_ -= increment;
      return false;
    }
    return true;
  }

  bool tryDeallocateResource(int64_t decrement) override {
    RELEASE_ASSERT(decrement <= current_,
                   "Cannot deallocate resource, current resource usage is lower than decrement");
    int64_t new_val = (current_ -= decrement);
    if (new_val < 0) {
      current_ += decrement;
      return false;
    }
    return true;
  }

  int64_t currentResourceUsage() const override { return current_.load(); }
  int64_t maxResourceUsage() const override { return max_; }

private:
  int64_t max_;
  std::atomic<int64_t> current_;
};

template <class ConfigType>
class FakeResourceMonitorFactory : public Server::Configuration::ResourceMonitorFactory {
public:
  FakeResourceMonitorFactory(const std::string& name) : name_(name) {}

  absl::StatusOr<Server::ResourceMonitorPtr>
  createResourceMonitor(const Protobuf::Message&,
                        Server::Configuration::ResourceMonitorFactoryContext& context) override {
    auto monitor = std::make_unique<FakeResourceMonitor>(context.mainThreadDispatcher());
    monitor_ = monitor.get();
    monitors_.push_back(monitor.get());
    return monitor;
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return ProtobufTypes::MessagePtr{new ConfigType()};
  }

  std::string name() const override { return name_; }

  FakeResourceMonitor* monitor_{nullptr}; // not owned
  std::vector<FakeResourceMonitor*> monitors_;
  const std::string name_;
};

template <class ConfigType>
class FakeSynchronousFeedbackResourceMonitorFactory
    : public Server::Configuration::ResourceMonitorFactory {
public:
  FakeSynchronousFeedbackResourceMonitorFactory(const std::string& name) : name_(name) {}

  absl::StatusOr<Server::ResourceMonitorPtr>
  createResourceMonitor(const Protobuf::Message&,
                        Server::Configuration::ResourceMonitorFactoryContext&) override {
    if (!status_.ok()) {
      return status_;
    }
    auto monitor = std::make_unique<StrictMock<MockSynchronousFeedbackResourceMonitor>>();
    monitor_ = monitor.get();
    return monitor;
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return ProtobufTypes::MessagePtr{new ConfigType()};
  }

  std::string name() const override { return name_; }

  StrictMock<MockSynchronousFeedbackResourceMonitor>* monitor_{nullptr}; // not owned
  absl::Status status_{absl::OkStatus()};
  const std::string name_;
};

template <class ConfigType>
class FakeProactiveResourceMonitorFactory
    : public Server::Configuration::ProactiveResourceMonitorFactory {
public:
  FakeProactiveResourceMonitorFactory(const std::string& name) : name_(name) {}

  Server::ProactiveResourceMonitorPtr
  createProactiveResourceMonitor(const Protobuf::Message&,
                                 Server::Configuration::ResourceMonitorFactoryContext&) override {
    auto monitor = std::make_unique<FakeProactiveResourceMonitor>(3);
    monitor_ = monitor.get();
    return monitor;
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return ProtobufTypes::MessagePtr{new ConfigType()};
  }

  std::string name() const override { return name_; }

  FakeProactiveResourceMonitor* monitor_{nullptr}; // not owned
  const std::string name_;
};

class TestOverloadManager : public OverloadManagerImpl {
public:
  TestOverloadManager(Event::Dispatcher& dispatcher, Stats::Scope& stats_scope,
                      ThreadLocal::SlotAllocator& slot_allocator,
                      const envoy::config::overload::v3::OverloadManager& config,
                      ProtobufMessage::ValidationVisitor& validation_visitor, Api::Api& api,
                      const Server::MockOptions& options, Runtime::Loader& runtime,
                      absl::Status& creation_status)
      : OverloadManagerImpl(dispatcher, stats_scope, slot_allocator, config, validation_visitor,
                            api, options, runtime, creation_status) {
    THROW_IF_NOT_OK_REF(creation_status);
    EXPECT_CALL(*this, createScaledRangeTimerManager)
        .Times(AnyNumber())
        .WillRepeatedly(Invoke(this, &TestOverloadManager::createDefaultScaledRangeTimerManager));
  }

  MOCK_METHOD(Event::ScaledRangeTimerManagerPtr, createScaledRangeTimerManager,
              (Event::Dispatcher&, const Event::ScaledTimerTypeMapConstSharedPtr&),
              (const, override));

private:
  Event::ScaledRangeTimerManagerPtr createDefaultScaledRangeTimerManager(
      Event::Dispatcher& dispatcher,
      const Event::ScaledTimerTypeMapConstSharedPtr& timer_minimums) const {
    return OverloadManagerImpl::createScaledRangeTimerManager(dispatcher, timer_minimums);
  }
};

class OverloadManagerImplTest : public testing::Test {
protected:
  OverloadManagerImplTest()
      : factory1_("envoy.resource_monitors.fake_resource1"),
        factory2_("envoy.resource_monitors.fake_resource2"),
        factory3_("envoy.resource_monitors.fake_resource3"),
        factory4_("envoy.resource_monitors.fake_resource4"),
        factory5_("envoy.resource_monitors.global_downstream_max_connections"),
        sf_factory1_("envoy.resource_monitors.fake_synchronous_feedback_resource1"),
        sf_factory2_("envoy.resource_monitors.fake_synchronous_feedback_resource2"),
        register_factory1_(factory1_), register_factory2_(factory2_), register_factory3_(factory3_),
        register_factory4_(factory4_), register_factory5_(factory5_),
        register_sf_factory1_(sf_factory1_), register_sf_factory2_(sf_factory2_),
        api_(Api::createApiForTest(stats_)) {
    ON_CALL(dispatcher_, createTimer_(_)).WillByDefault([&](Event::TimerCb cb) {
      timer_cb_ = cb;
      return new NiceMock<Event::MockTimer>();
    });
  }

  void setDispatcherExpectation() {
    timer_ = new NiceMock<Event::MockTimer>();
    EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce([&](Event::TimerCb cb) {
      timer_cb_ = cb;
      return timer_;
    });
  }

  envoy::config::overload::v3::OverloadManager parseConfig(const std::string& config) {
    envoy::config::overload::v3::OverloadManager proto;
    TestUtility::loadFromYaml(config, proto);
    return proto;
  }

  std::unique_ptr<TestOverloadManager>
  createOverloadManager(const envoy::config::overload::v3::OverloadManager& config) {
    absl::Status creation_status = absl::OkStatus();
    return std::make_unique<TestOverloadManager>(dispatcher_, *stats_.rootScope(), thread_local_,
                                                 config, validation_visitor_, *api_, options_,
                                                 runtime_, creation_status);
  }

  std::unique_ptr<TestOverloadManager> createOverloadManager(const std::string& config) {
    return createOverloadManager(parseConfig(config));
  }

  FakeResourceMonitorFactory<Envoy::Protobuf::Struct> factory1_;
  FakeResourceMonitorFactory<Envoy::Protobuf::Timestamp> factory2_;
  FakeResourceMonitorFactory<Envoy::Protobuf::Duration> factory3_;
  FakeResourceMonitorFactory<Envoy::Protobuf::StringValue> factory4_;
  FakeProactiveResourceMonitorFactory<Envoy::Protobuf::BoolValue> factory5_;
  FakeSynchronousFeedbackResourceMonitorFactory<Envoy::Protobuf::DoubleValue> sf_factory1_;
  FakeSynchronousFeedbackResourceMonitorFactory<Envoy::Protobuf::Int64Value> sf_factory2_;
  Registry::InjectFactory<Configuration::ResourceMonitorFactory> register_factory1_;
  Registry::InjectFactory<Configuration::ResourceMonitorFactory> register_factory2_;
  Registry::InjectFactory<Configuration::ResourceMonitorFactory> register_factory3_;
  Registry::InjectFactory<Configuration::ResourceMonitorFactory> register_factory4_;
  Registry::InjectFactory<Configuration::ProactiveResourceMonitorFactory> register_factory5_;
  Registry::InjectFactory<Configuration::ResourceMonitorFactory> register_sf_factory1_;
  Registry::InjectFactory<Configuration::ResourceMonitorFactory> register_sf_factory2_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  NiceMock<Event::MockTimer>* timer_; // not owned
  Stats::TestUtil::TestStore stats_;
  NiceMock<ThreadLocal::MockInstance> thread_local_;
  Event::TimerCb timer_cb_;
  NiceMock<ProtobufMessage::MockValidationVisitor> validation_visitor_;
  Api::ApiPtr api_;
  Server::MockOptions options_;
  NiceMock<Runtime::MockLoader> runtime_;
};

constexpr char kRegularStateConfig[] = R"YAML(
  refresh_interval:
    seconds: 1
  resource_monitors:
    - name: envoy.resource_monitors.fake_resource1
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Struct
    - name: envoy.resource_monitors.fake_resource2
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Timestamp
    - name: envoy.resource_monitors.fake_resource3
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Duration
    - name: envoy.resource_monitors.fake_resource4
      typed_config:
        "@type": type.googleapis.com/google.protobuf.StringValue
  actions:
    - name: envoy.overload_actions.stop_accepting_requests
      triggers:
        - name: envoy.resource_monitors.fake_resource1
          threshold:
            value: 0.9
        - name: envoy.resource_monitors.fake_resource2
          threshold:
            value: 0.8
        - name: envoy.resource_monitors.fake_resource3
          scaled:
            scaling_threshold: 0.5
            saturation_threshold: 0.8
        - name: envoy.resource_monitors.fake_resource4
          scaled:
            scaling_threshold: 0.5
            saturation_threshold: 0.8
)YAML";

constexpr char proactiveResourceConfig[] = R"YAML(
  refresh_interval:
    seconds: 1
  resource_monitors:
    - name: envoy.resource_monitors.fake_resource1
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Struct
    - name: envoy.resource_monitors.global_downstream_max_connections
      typed_config:
        "@type": type.googleapis.com/google.protobuf.BoolValue
  actions:
    - name: envoy.overload_actions.shrink_heap
      triggers:
        - name: envoy.resource_monitors.global_downstream_max_connections
          threshold:
            value: 0.5
)YAML";

TEST_F(OverloadManagerImplTest, CallbackOnlyFiresWhenStateChanges) {
  setDispatcherExpectation();

  auto manager(createOverloadManager(kRegularStateConfig));
  bool is_active = false;
  int cb_count = 0;
  manager->registerForAction("envoy.overload_actions.stop_accepting_requests", dispatcher_,
                             [&](OverloadActionState state) {
                               is_active = state.isSaturated();
                               cb_count++;
                             });
  // This overload action callback should never be fired as the action is
  // unknown and unconfigured to a trigger.
  manager->registerForAction("envoy.overload_actions.unknown_action", dispatcher_,
                             [&](OverloadActionState) { EXPECT_TRUE(false); });
  manager->start();

  EXPECT_FALSE(manager->getThreadLocalOverloadState().isResourceMonitorEnabled(
      OverloadProactiveResourceName::GlobalDownstreamMaxConnections));

  Stats::Gauge& active_gauge =
      stats_.gauge("overload.envoy.overload_actions.stop_accepting_requests.active",
                   Stats::Gauge::ImportMode::Accumulate);
  Stats::Gauge& scale_percent_gauge =
      stats_.gauge("overload.envoy.overload_actions.stop_accepting_requests.scale_percent",
                   Stats::Gauge::ImportMode::Accumulate);
  Stats::Gauge& pressure_gauge1 =
      stats_.gauge("overload.envoy.resource_monitors.fake_resource1.pressure",
                   Stats::Gauge::ImportMode::NeverImport);
  Stats::Gauge& pressure_gauge2 =
      stats_.gauge("overload.envoy.resource_monitors.fake_resource2.pressure",
                   Stats::Gauge::ImportMode::NeverImport);
  const OverloadActionState& action_state = manager->getThreadLocalOverloadState().getState(
      "envoy.overload_actions.stop_accepting_requests");

  // Update does not exceed fake_resource1 trigger threshold, no callback expected
  factory1_.monitor_->setPressure(0.5);
  timer_cb_();
  EXPECT_FALSE(is_active);
  EXPECT_THAT(action_state, AllOf(Property(&OverloadActionState::isSaturated, false),
                                  Property(&OverloadActionState::value, UnitFloat::min())));
  EXPECT_EQ(0, cb_count);
  EXPECT_EQ(0, active_gauge.value());
  EXPECT_EQ(0, scale_percent_gauge.value());
  EXPECT_EQ(50, pressure_gauge1.value());

  // Update exceeds fake_resource1 trigger threshold, callback is expected
  factory1_.monitor_->setPressure(0.95);
  timer_cb_();
  EXPECT_TRUE(is_active);
  EXPECT_TRUE(action_state.isSaturated());
  EXPECT_EQ(1, cb_count);
  EXPECT_EQ(1, active_gauge.value());
  EXPECT_EQ(100, scale_percent_gauge.value());
  EXPECT_EQ(95, pressure_gauge1.value());

  // Callback should not be invoked if action state does not change
  factory1_.monitor_->setPressure(0.94);
  timer_cb_();
  EXPECT_TRUE(is_active);
  EXPECT_TRUE(action_state.isSaturated());
  EXPECT_EQ(1, cb_count);
  EXPECT_EQ(94, pressure_gauge1.value());

  // The action is already active for fake_resource1 so no callback expected
  factory2_.monitor_->setPressure(0.9);
  timer_cb_();
  EXPECT_TRUE(is_active);
  EXPECT_TRUE(action_state.isSaturated());
  EXPECT_EQ(1, cb_count);
  EXPECT_EQ(90, pressure_gauge2.value());

  // The action remains active for fake_resource2 so no callback expected
  factory1_.monitor_->setPressure(0.5);
  timer_cb_();
  EXPECT_TRUE(is_active);
  EXPECT_TRUE(action_state.isSaturated());
  EXPECT_EQ(1, cb_count);
  EXPECT_EQ(50, pressure_gauge1.value());
  EXPECT_EQ(90, pressure_gauge2.value());

  // Both become inactive so callback is expected
  factory2_.monitor_->setPressure(0.3);
  timer_cb_();
  EXPECT_FALSE(is_active);
  EXPECT_THAT(action_state, AllOf(Property(&OverloadActionState::isSaturated, false),
                                  Property(&OverloadActionState::value, UnitFloat::min())));
  EXPECT_EQ(2, cb_count);
  EXPECT_EQ(30, pressure_gauge2.value());

  // Different triggers, both become active, only one callback expected
  factory1_.monitor_->setPressure(0.97);
  factory2_.monitor_->setPressure(0.96);
  timer_cb_();
  EXPECT_TRUE(is_active);
  EXPECT_TRUE(action_state.isSaturated());
  EXPECT_EQ(3, cb_count);
  EXPECT_EQ(97, pressure_gauge1.value());
  EXPECT_EQ(96, pressure_gauge2.value());

  // Different triggers, both become inactive, only one callback expected
  factory1_.monitor_->setPressure(0.41);
  factory2_.monitor_->setPressure(0.42);
  timer_cb_();
  EXPECT_FALSE(is_active);
  EXPECT_THAT(action_state, AllOf(Property(&OverloadActionState::isSaturated, false),
                                  Property(&OverloadActionState::value, UnitFloat::min())));
  EXPECT_EQ(4, cb_count);
  EXPECT_EQ(41, pressure_gauge1.value());
  EXPECT_EQ(42, pressure_gauge2.value());

  manager->stop();
}

TEST_F(OverloadManagerImplTest, ScaledTrigger) {
  setDispatcherExpectation();

  auto manager(createOverloadManager(kRegularStateConfig));
  manager->start();
  const auto& action_state = manager->getThreadLocalOverloadState().getState(
      "envoy.overload_actions.stop_accepting_requests");
  Stats::Gauge& active_gauge =
      stats_.gauge("overload.envoy.overload_actions.stop_accepting_requests.active",
                   Stats::Gauge::ImportMode::Accumulate);
  Stats::Gauge& scale_percent_gauge =
      stats_.gauge("overload.envoy.overload_actions.stop_accepting_requests.scale_percent",
                   Stats::Gauge::ImportMode::Accumulate);

  factory3_.monitor_->setPressure(0.5);
  timer_cb_();

  EXPECT_THAT(action_state, AllOf(Property(&OverloadActionState::isSaturated, false),
                                  Property(&OverloadActionState::value, UnitFloat::min())));
  EXPECT_EQ(0, active_gauge.value());
  EXPECT_EQ(0, scale_percent_gauge.value());

  // The trigger for fake_resource3 is a scaled trigger with a min of 0.5 and a max of 0.8. Set
  // the current pressure value to halfway in that range.
  factory3_.monitor_->setPressure(0.65);
  timer_cb_();

  EXPECT_EQ(action_state.value(), UnitFloat(0.5) /* = 0.65 / (0.8 - 0.5) */);
  EXPECT_EQ(0, active_gauge.value());
  EXPECT_EQ(50, scale_percent_gauge.value());

  factory3_.monitor_->setPressure(0.8);
  timer_cb_();

  EXPECT_TRUE(action_state.isSaturated());
  EXPECT_EQ(1, active_gauge.value());
  EXPECT_EQ(100, scale_percent_gauge.value());

  factory3_.monitor_->setPressure(0.9);
  timer_cb_();

  EXPECT_TRUE(action_state.isSaturated());
  EXPECT_EQ(1, active_gauge.value());
  EXPECT_EQ(100, scale_percent_gauge.value());
}

TEST_F(OverloadManagerImplTest, FailedUpdates) {
  setDispatcherExpectation();
  auto manager(createOverloadManager(kRegularStateConfig));
  manager->start();
  Stats::Counter& failed_updates =
      stats_.counter("overload.envoy.resource_monitors.fake_resource1.failed_updates");

  factory1_.monitor_->setError();
  timer_cb_();
  EXPECT_EQ(1, failed_updates.value());
  timer_cb_();
  EXPECT_EQ(2, failed_updates.value());

  manager->stop();
}

TEST_F(OverloadManagerImplTest, AggregatesMultipleResourceUpdates) {
  setDispatcherExpectation();
  auto manager(createOverloadManager(kRegularStateConfig));
  manager->start();

  const OverloadActionState& action_state = manager->getThreadLocalOverloadState().getState(
      "envoy.overload_actions.stop_accepting_requests");

  factory1_.monitor_->setUpdateAsync(true);

  // Monitor 2 will respond immediately at the timer callback, but that won't push an update to
  // the thread-local state because monitor 1 hasn't finished its update yet.
  factory2_.monitor_->setPressure(1.0);
  timer_cb_();

  EXPECT_FALSE(action_state.isSaturated());

  // Once the last monitor publishes, the change to the action takes effect.
  factory1_.monitor_->publishUpdate();
  EXPECT_TRUE(action_state.isSaturated());
}

TEST_F(OverloadManagerImplTest, DelayedUpdatesAreCoalesced) {
  setDispatcherExpectation();
  auto manager(createOverloadManager(kRegularStateConfig));
  manager->start();

  const OverloadActionState& action_state = manager->getThreadLocalOverloadState().getState(
      "envoy.overload_actions.stop_accepting_requests");

  factory3_.monitor_->setUpdateAsync(true);
  factory4_.monitor_->setUpdateAsync(true);

  timer_cb_();
  // When monitor 3 publishes its update, the action won't be visible to the thread-local state
  factory3_.monitor_->setPressure(0.6);
  factory3_.monitor_->publishUpdate();
  EXPECT_EQ(action_state.value(), UnitFloat::min());

  // Now when monitor 4 publishes a larger value, the update from monitor 3 is skipped.
  EXPECT_FALSE(action_state.isSaturated());
  factory4_.monitor_->setPressure(0.65);
  factory4_.monitor_->publishUpdate();
  EXPECT_EQ(action_state.value(), UnitFloat(0.5) /* = (0.65 - 0.5) / (0.8 - 0.5) */);
}

TEST_F(OverloadManagerImplTest, FlushesUpdatesEvenWithOneUnresponsive) {
  setDispatcherExpectation();
  auto manager(createOverloadManager(kRegularStateConfig));
  manager->start();

  const OverloadActionState& action_state = manager->getThreadLocalOverloadState().getState(
      "envoy.overload_actions.stop_accepting_requests");

  // Set monitor 1 to async, but never publish updates for it.
  factory1_.monitor_->setUpdateAsync(true);

  // Monitor 2 will respond immediately at the timer callback, but that won't push an update to
  // the thread-local state because monitor 1 hasn't finished its update yet.
  factory2_.monitor_->setPressure(1.0);
  timer_cb_();

  EXPECT_FALSE(action_state.isSaturated());
  // A second timer callback will flush the update from monitor 2, even though monitor 1 is
  // unresponsive.
  timer_cb_();
  EXPECT_TRUE(action_state.isSaturated());
}

TEST_F(OverloadManagerImplTest, SkippedUpdates) {
  setDispatcherExpectation();

  auto manager(createOverloadManager(kRegularStateConfig));
  manager->start();
  Stats::Counter& skipped_updates =
      stats_.counter("overload.envoy.resource_monitors.fake_resource1.skipped_updates");
  Stats::Gauge& pressure_gauge1 =
      stats_.gauge("overload.envoy.resource_monitors.fake_resource1.pressure",
                   Stats::Gauge::ImportMode::NeverImport);

  factory1_.monitor_->setUpdateAsync(true);
  EXPECT_EQ(0, pressure_gauge1.value());
  factory1_.monitor_->setPressure(0.3);

  timer_cb_();
  EXPECT_EQ(0, skipped_updates.value());
  timer_cb_();
  EXPECT_EQ(1, skipped_updates.value());
  timer_cb_();
  EXPECT_EQ(2, skipped_updates.value());

  factory1_.monitor_->publishUpdate();
  EXPECT_EQ(30, pressure_gauge1.value());

  timer_cb_();
  EXPECT_EQ(2, skipped_updates.value());

  manager->stop();
}

constexpr char kReducedTimeoutsConfig[] = R"YAML(
  refresh_interval:
    seconds: 1
  resource_monitors:
    - name: envoy.resource_monitors.fake_resource1
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Struct
  actions:
    - name: envoy.overload_actions.reduce_timeouts
      typed_config:
        "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
        timer_scale_factors:
          - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
            min_timeout: 2s
          - timer: HTTP_DOWNSTREAM_STREAM_IDLE
            min_scale: { value: 10 } # percent
          - timer: TRANSPORT_SOCKET_CONNECT
            min_scale: { value: 40 } # percent
          - timer: HTTP_DOWNSTREAM_CONNECTION_MAX
            min_scale: { value: 20 } # percent
      triggers:
        - name: "envoy.resource_monitors.fake_resource1"
          scaled:
            scaling_threshold: 0.5
            saturation_threshold: 1.0
  )YAML";

constexpr char kReducedTimeoutsConfigWithFlush[] = R"YAML(
  refresh_interval:
    seconds: 1
  resource_monitors:
    - name: envoy.resource_monitors.fake_resource1
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Struct
  actions:
    - name: envoy.overload_actions.reduce_timeouts
      typed_config:
        "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
        timer_scale_factors:
          - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
            min_timeout: 2s
          - timer: HTTP_DOWNSTREAM_STREAM_IDLE
            min_scale: { value: 10 } # percent
          - timer: TRANSPORT_SOCKET_CONNECT
            min_scale: { value: 40 } # percent
          - timer: HTTP_DOWNSTREAM_CONNECTION_MAX
            min_scale: { value: 20 } # percent
          - timer: HTTP_DOWNSTREAM_STREAM_FLUSH
            min_scale: { value: 30 } # percent
      triggers:
        - name: "envoy.resource_monitors.fake_resource1"
          scaled:
            scaling_threshold: 0.5
            saturation_threshold: 1.0
  )YAML";

// These are the timer types according to the reduced timeouts config above.
constexpr std::pair<TimerType, Event::ScaledTimerMinimum> kReducedTimeoutsMinimums[]{
    {TimerType::HttpDownstreamIdleConnectionTimeout,
     Event::AbsoluteMinimum(std::chrono::seconds(2))},
    {TimerType::HttpDownstreamIdleStreamTimeout, Event::ScaledMinimum(UnitFloat(0.1))},
    {TimerType::TransportSocketConnectTimeout, Event::ScaledMinimum(UnitFloat(0.4))},
    {TimerType::HttpDownstreamMaxConnectionTimeout, Event::ScaledMinimum(UnitFloat(0.2))},
};

constexpr std::pair<TimerType, Event::ScaledTimerMinimum> kReducedTimeoutsMinimumsWithFlush[]{
    {TimerType::HttpDownstreamIdleConnectionTimeout,
     Event::AbsoluteMinimum(std::chrono::seconds(2))},
    {TimerType::HttpDownstreamIdleStreamTimeout, Event::ScaledMinimum(UnitFloat(0.1))},
    {TimerType::TransportSocketConnectTimeout, Event::ScaledMinimum(UnitFloat(0.4))},
    {TimerType::HttpDownstreamMaxConnectionTimeout, Event::ScaledMinimum(UnitFloat(0.2))},
    {TimerType::HttpDownstreamStreamFlush, Event::ScaledMinimum(UnitFloat(0.3))},
};

TEST_F(OverloadManagerImplTest, CreateScaledTimerManager) {
  auto manager(createOverloadManager(kReducedTimeoutsConfig));

  auto* mock_scaled_timer_manager = new Event::MockScaledRangeTimerManager();

  Event::ScaledTimerTypeMapConstSharedPtr timer_minimums;
  EXPECT_CALL(*manager, createScaledRangeTimerManager)
      .WillOnce(
          DoAll(SaveArg<1>(&timer_minimums),
                Return(ByMove(Event::ScaledRangeTimerManagerPtr{mock_scaled_timer_manager}))));

  Event::MockDispatcher mock_dispatcher;
  auto scaled_timer_manager = manager->scaledTimerFactory()(mock_dispatcher);

  EXPECT_EQ(scaled_timer_manager.get(), mock_scaled_timer_manager);
  EXPECT_THAT(timer_minimums, Pointee(UnorderedElementsAreArray(kReducedTimeoutsMinimums)));
}

TEST_F(OverloadManagerImplTest, CreateScaledTimerManagerWithFlush) {
  auto manager(createOverloadManager(kReducedTimeoutsConfigWithFlush));

  auto* mock_scaled_timer_manager = new Event::MockScaledRangeTimerManager();

  Event::ScaledTimerTypeMapConstSharedPtr timer_minimums;
  EXPECT_CALL(*manager, createScaledRangeTimerManager)
      .WillOnce(
          DoAll(SaveArg<1>(&timer_minimums),
                Return(ByMove(Event::ScaledRangeTimerManagerPtr{mock_scaled_timer_manager}))));

  Event::MockDispatcher mock_dispatcher;
  auto scaled_timer_manager = manager->scaledTimerFactory()(mock_dispatcher);

  EXPECT_EQ(scaled_timer_manager.get(), mock_scaled_timer_manager);
  EXPECT_THAT(timer_minimums,
              Pointee(UnorderedElementsAreArray(kReducedTimeoutsMinimumsWithFlush)));
}

TEST_F(OverloadManagerImplTest, AdjustScaleFactor) {
  setDispatcherExpectation();
  auto manager(createOverloadManager(kReducedTimeoutsConfig));

  auto* mock_scaled_timer_manager = new Event::MockScaledRangeTimerManager();
  EXPECT_CALL(*manager, createScaledRangeTimerManager)
      .WillOnce(Return(ByMove(Event::ScaledRangeTimerManagerPtr{mock_scaled_timer_manager})));

  Event::MockDispatcher mock_dispatcher;
  auto scaled_timer_manager = manager->scaledTimerFactory()(mock_dispatcher);

  manager->start();

  EXPECT_CALL(mock_dispatcher, post).WillOnce([](Event::PostCb cb) { cb(); });
  // The scaled trigger has range [0.5, 1.0] so 0.6 should map to a scale value of 0.2, which means
  // a timer scale factor of 0.8 (1 - 0.2).
  EXPECT_CALL(*mock_scaled_timer_manager,
              setScaleFactor(Property(&UnitFloat::value, FloatNear(0.8, 0.00001))));
  factory1_.monitor_->setPressure(0.6);

  timer_cb_();
}

TEST_F(OverloadManagerImplTest, DuplicateResourceMonitor) {
  const std::string config = R"EOF(
    resource_monitors:
      - name: "envoy.resource_monitors.fake_resource1"
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
      - name: "envoy.resource_monitors.fake_resource1"
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
  )EOF";

  EXPECT_THROW_WITH_REGEX(createOverloadManager(config), EnvoyException,
                          "Duplicate resource monitor .*");
}

TEST_F(OverloadManagerImplTest, MultipleResourceMonitorsOfSameTypeWithDifferentNames) {
  const std::string config = R"EOF(
    refresh_interval:
      seconds: 1
    resource_monitors:
      - name: "custom_monitor_one"
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
      - name: "custom_monitor_two"
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
    actions:
      - name: "envoy.overload_actions.stop_accepting_requests"
        triggers:
          - name: "custom_monitor_one"
            threshold:
              value: 0.9
          - name: "custom_monitor_two"
            threshold:
              value: 0.5
  )EOF";

  setDispatcherExpectation();
  auto manager(createOverloadManager(config));
  manager->start();

  ASSERT_EQ(2, factory1_.monitors_.size());
  auto* monitor1 = factory1_.monitors_[0];
  auto* monitor2 = factory1_.monitors_[1];

  Stats::Gauge& pressure1 =
      stats_.gauge("overload.custom_monitor_one.pressure", Stats::Gauge::ImportMode::NeverImport);
  Stats::Gauge& pressure2 =
      stats_.gauge("overload.custom_monitor_two.pressure", Stats::Gauge::ImportMode::NeverImport);

  const OverloadActionState& action_state = manager->getThreadLocalOverloadState().getState(
      "envoy.overload_actions.stop_accepting_requests");

  // Set monitor1 to 0.2 and monitor2 to 0.4. Neither exceeds threshold.
  monitor1->setPressure(0.2);
  monitor2->setPressure(0.4);
  timer_cb_();

  EXPECT_EQ(20, pressure1.value());
  EXPECT_EQ(40, pressure2.value());
  EXPECT_FALSE(action_state.isSaturated());

  // Set monitor2 to 0.6. It exceeds custom_monitor_two's 0.5 threshold,
  // saturating the action.
  monitor2->setPressure(0.6);
  timer_cb_();

  EXPECT_EQ(20, pressure1.value());
  EXPECT_EQ(60, pressure2.value());
  EXPECT_TRUE(action_state.isSaturated());
}

TEST_F(OverloadManagerImplTest, DuplicateProactiveResourceMonitor) {
  const std::string config = R"EOF(
    resource_monitors:
      - name: "envoy.resource_monitors.global_downstream_max_connections"
        typed_config:
          "@type": type.googleapis.com/google.protobuf.BoolValue
      - name: "envoy.resource_monitors.global_downstream_max_connections"
        typed_config:
          "@type": type.googleapis.com/google.protobuf.BoolValue
  )EOF";

  EXPECT_THROW_WITH_REGEX(createOverloadManager(config), EnvoyException,
                          "Duplicate resource monitor .*");
}

TEST_F(OverloadManagerImplTest, DuplicateOverloadAction) {
  const std::string config = R"EOF(
    actions:
      - name: "envoy.overload_actions.shrink_heap"
      - name: "envoy.overload_actions.shrink_heap"
  )EOF";

  EXPECT_THROW_WITH_REGEX(createOverloadManager(config), EnvoyException,
                          "Duplicate overload action .*");
}

TEST_F(OverloadManagerImplTest, ActionWithUnexpectedTypedConfig) {
  const std::string config = R"EOF(
    actions:
      - name: "envoy.overload_actions.stop_accepting_requests"
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Empty
  )EOF";

  EXPECT_THROW_WITH_REGEX(createOverloadManager(config), EnvoyException,
                          ".* unexpected .* typed_config .*");
}

TEST_F(OverloadManagerImplTest, ShrinkHeapWithTypedConfig) {
  const std::string config = R"EOF(
    resource_monitors:
      - name: "envoy.resource_monitors.fake_resource1"
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
    actions:
      - name: "envoy.overload_actions.shrink_heap"
        typed_config:
          "@type": type.googleapis.com/envoy.config.overload.v3.ShrinkHeapConfig
          timer_interval: 5s
          max_unfreed_memory_bytes: 52428800
        triggers:
          - name: "envoy.resource_monitors.fake_resource1"
            threshold:
              value: 0.9
  )EOF";

  auto manager(createOverloadManager(config));
  auto config_opt = manager->getShrinkHeapConfig();
  ASSERT_TRUE(config_opt.has_value());
  EXPECT_EQ(config_opt->timer_interval().seconds(), 5);
  EXPECT_EQ(config_opt->max_unfreed_memory_bytes().value(), 52428800);
}

TEST_F(OverloadManagerImplTest, ShrinkHeapWithWrongTypedConfig) {
  const std::string config = R"EOF(
    actions:
      - name: "envoy.overload_actions.shrink_heap"
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Empty
  )EOF";

  EXPECT_THROW_WITH_REGEX(createOverloadManager(config), EnvoyException,
                          "Unable to unpack as .*ShrinkHeapConfig");
}

TEST_F(OverloadManagerImplTest, ShrinkHeapWithoutTypedConfig) {
  const std::string config = R"EOF(
    resource_monitors:
      - name: "envoy.resource_monitors.fake_resource1"
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
    actions:
      - name: "envoy.overload_actions.shrink_heap"
        triggers:
          - name: "envoy.resource_monitors.fake_resource1"
            threshold:
              value: 0.9
  )EOF";

  auto manager(createOverloadManager(config));
  auto config_opt = manager->getShrinkHeapConfig();
  EXPECT_FALSE(config_opt.has_value());
}

TEST_F(OverloadManagerImplTest, ReduceTimeoutsWithoutTypedConfig) {
  const std::string config = R"EOF(
    actions:
      - name: "envoy.overload_actions.reduce_timeouts"
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      createOverloadManager(config), EnvoyException,
      "Overload action \"envoy.overload_actions.reduce_timeouts\" requires typed_config");
}

TEST_F(OverloadManagerImplTest, ReduceTimeoutsWithWrongTypedConfigMessage) {
  const std::string config = R"EOF(
    actions:
      - name: "envoy.overload_actions.reduce_timeouts"
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            key: value
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(createOverloadManager(config), EnvoyException,
                            "typed_config resolves to google.protobuf.Struct instead of "
                            "envoy.config.overload.v3.ScaleTimersOverloadActionConfig");
}

TEST_F(OverloadManagerImplTest, ActionWithEmptyTypedConfigIsRejected) {
  const std::string config = R"EOF(
    actions:
      - name: "connection_idle_timeouts"
        typed_config: {}
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(createOverloadManager(config), EnvoyException,
                            "Overload action \"connection_idle_timeouts\" has an invalid "
                            "typed_config: type_url is empty");
}

TEST_F(OverloadManagerImplTest, ReduceTimeoutsWithNoTimersSpecified) {
  const std::string config = R"EOF(
    actions:
      - name: "envoy.overload_actions.reduce_timeouts"
        typed_config:
          "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
  )EOF";

  EXPECT_THROW_WITH_REGEX(createOverloadManager(config), EnvoyException,
                          ".* constraint validation failed.*");
}

TEST_F(OverloadManagerImplTest, NamedReduceTimeoutsWithTypedStructConfig) {
  const std::string config = R"EOF(
    actions:
      - name: "connection_idle_timeouts"
        typed_config:
          "@type": type.googleapis.com/xds.type.v3.TypedStruct
          type_url: type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
          value:
            timer_scale_factors:
              - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
                min_timeout: 1s
  )EOF";

  EXPECT_NO_THROW(createOverloadManager(config));
}

TEST_F(OverloadManagerImplTest, NamedReduceTimeoutsWithLegacyTypedStructConfig) {
  const std::string config = R"EOF(
    actions:
      - name: "connection_idle_timeouts"
        typed_config:
          "@type": type.googleapis.com/udpa.type.v1.TypedStruct
          type_url: type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
          value:
            timer_scale_factors:
              - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
                min_timeout: 1s
  )EOF";

  EXPECT_NO_THROW(createOverloadManager(config));
}

TEST_F(OverloadManagerImplTest, NamedReduceTimeoutsWithMalformedTypedStructConfig) {
  const std::string config = R"EOF(
    actions:
      - name: "connection_idle_timeouts"
        typed_config:
          "@type": type.googleapis.com/xds.type.v3.TypedStruct
          type_url: type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
          value:
            timer_scale_factors:
              - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
                min_timeout: 1s
  )EOF";

  auto proto = parseConfig(config);
  proto.mutable_actions(0)->mutable_typed_config()->set_value("malformed");
  EXPECT_THROW_WITH_REGEX(createOverloadManager(proto), EnvoyException,
                          "Overload action \"connection_idle_timeouts\" has an invalid "
                          "typed_config: Unable to unpack as xds.type.v3.TypedStruct");
}

TEST_F(OverloadManagerImplTest, NamedActionWithoutScaleTimersConfigIsRejected) {
  const std::string config = R"EOF(
    actions:
      - name: "connection_idle_timeouts"
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Empty
  )EOF";

  EXPECT_THROW_WITH_REGEX(createOverloadManager(config), EnvoyException,
                          "Unknown Overload Manager Action connection_idle_timeouts");
}

TEST_F(OverloadManagerImplTest, NamedReduceTimeoutsCannotUseAnotherWellKnownActionName) {
  const std::string config = R"EOF(
    actions:
      - name: "envoy.overload_actions.stop_accepting_requests"
        typed_config:
          "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
          timer_scale_factors:
            - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
              min_timeout: 1s
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      createOverloadManager(config), EnvoyException,
      "Overload action name \"envoy.overload_actions.stop_accepting_requests\" conflicts with its "
      "typed config");
}

TEST_F(OverloadManagerImplTest, NamedReduceTimeoutsCannotUseReservedActionName) {
  const std::string config = R"EOF(
    actions:
      - name: "envoy.overload_actions.custom_reduce_timeouts"
        typed_config:
          "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
          timer_scale_factors:
            - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
              min_timeout: 1s
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      createOverloadManager(config), EnvoyException,
      "Overload action name \"envoy.overload_actions.custom_reduce_timeouts\" uses reserved prefix "
      "\"envoy.overload_actions.\"");
}

TEST_F(OverloadManagerImplTest, OverloadActionCannotShareNameWithLoadShedPoint) {
  const std::string config = R"EOF(
    resource_monitors:
      - name: "envoy.resource_monitors.fake_resource1"
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
    actions:
      - name: "connection_idle_timeouts"
        typed_config:
          "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
          timer_scale_factors:
            - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
              min_timeout: 1s
        triggers:
          - name: "envoy.resource_monitors.fake_resource1"
            threshold:
              value: 0.9
    loadshed_points:
      - name: "connection_idle_timeouts"
        triggers:
          - name: "envoy.resource_monitors.fake_resource1"
            threshold:
              value: 0.9
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      createOverloadManager(config), EnvoyException,
      "Load shed point \"connection_idle_timeouts\" conflicts with an overload action of the same "
      "name");
}

TEST_F(OverloadManagerImplTest, ReduceTimeoutsTimerConfiguredByMultipleActions) {
  const std::string config = R"EOF(
    actions:
      - name: "envoy.overload_actions.reduce_timeouts"
        typed_config:
          "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
          timer_scale_factors:
            - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
              min_timeout: 1s
      - name: "connection_idle_timeouts"
        typed_config:
          "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
          timer_scale_factors:
            - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
              min_timeout: 2s
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      createOverloadManager(config), EnvoyException,
      "Timer type is configured by both overload actions "
      "\"envoy.overload_actions.reduce_timeouts\" and \"connection_idle_timeouts\"");
}

TEST_F(OverloadManagerImplTest, TimerConfiguredByMultipleNamedReduceTimeoutsActions) {
  const std::string config = R"EOF(
    resource_monitors:
      - name: "envoy.resource_monitors.fake_resource1"
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
    actions:
      - name: "first_connection_timeouts"
        typed_config:
          "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
          timer_scale_factors:
            - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
              min_timeout: 1s
        triggers:
          - name: "envoy.resource_monitors.fake_resource1"
            threshold:
              value: 0.8
      - name: "second_connection_timeouts"
        typed_config:
          "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
          timer_scale_factors:
            - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
              min_timeout: 2s
        triggers:
          - name: "envoy.resource_monitors.fake_resource1"
            threshold:
              value: 0.9
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      createOverloadManager(config), EnvoyException,
      "Timer type is configured by both overload actions \"first_connection_timeouts\" and "
      "\"second_connection_timeouts\"");
}

constexpr char kMultipleReduceTimeoutsActionsConfig[] = R"YAML(
  refresh_interval:
    seconds: 1
  resource_monitors:
    - name: envoy.resource_monitors.fake_resource1
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Struct
    - name: envoy.resource_monitors.fake_resource2
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Timestamp
  actions:
    - name: envoy.overload_actions.reduce_timeouts
      typed_config:
        "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
        timer_scale_factors:
          - timer: HTTP_DOWNSTREAM_STREAM_IDLE
            min_scale: { value: 10 }
      triggers:
        - name: "envoy.resource_monitors.fake_resource1"
          scaled:
            scaling_threshold: 0.5
            saturation_threshold: 1.0
    - name: connection_idle_timeouts
      typed_config:
        "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
        timer_scale_factors:
          - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
            min_timeout: 1s
      triggers:
        - name: "envoy.resource_monitors.fake_resource2"
          scaled:
            scaling_threshold: 0.5
            saturation_threshold: 1.0
)YAML";

constexpr char kOnlyNamedReduceTimeoutsActionConfig[] = R"YAML(
  refresh_interval:
    seconds: 1
  resource_monitors:
    - name: envoy.resource_monitors.fake_resource1
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Struct
  actions:
    - name: connection_timeouts
      typed_config:
        "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
        timer_scale_factors:
          - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
            min_timeout: 1s
          - timer: HTTP_DOWNSTREAM_CONNECTION_MAX
            min_timeout: 2s
      triggers:
        - name: "envoy.resource_monitors.fake_resource1"
          scaled:
            scaling_threshold: 0.5
            saturation_threshold: 1.0
)YAML";

constexpr char kTwoNamedReduceTimeoutsActionsConfig[] = R"YAML(
  refresh_interval:
    seconds: 1
  resource_monitors:
    - name: envoy.resource_monitors.fake_resource1
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Struct
    - name: envoy.resource_monitors.fake_resource2
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Timestamp
  actions:
    - name: connection_idle_timeouts
      typed_config:
        "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
        timer_scale_factors:
          - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
            min_timeout: 1s
      triggers:
        - name: "envoy.resource_monitors.fake_resource1"
          scaled:
            scaling_threshold: 0.5
            saturation_threshold: 1.0
    - name: connection_max_timeouts
      typed_config:
        "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
        timer_scale_factors:
          - timer: HTTP_DOWNSTREAM_CONNECTION_MAX
            min_timeout: 2s
      triggers:
        - name: "envoy.resource_monitors.fake_resource2"
          scaled:
            scaling_threshold: 0.5
            saturation_threshold: 1.0
)YAML";

TEST_F(OverloadManagerImplTest, MultipleReduceTimeoutsActionsCreateStats) {
  auto manager(createOverloadManager(kMultipleReduceTimeoutsActionsConfig));

  const auto active_gauge = stats_.findGaugeByString("overload.connection_idle_timeouts.active");
  ASSERT_TRUE(active_gauge.has_value());
  EXPECT_EQ(0, active_gauge->value());
  const auto scale_percent_gauge =
      stats_.findGaugeByString("overload.connection_idle_timeouts.scale_percent");
  ASSERT_TRUE(scale_percent_gauge.has_value());
  EXPECT_EQ(0, scale_percent_gauge->value());
}

TEST_F(OverloadManagerImplTest, MultipleReduceTimeoutsActionsAdjustScaleFactorIndependently) {
  setDispatcherExpectation();
  auto manager(createOverloadManager(kMultipleReduceTimeoutsActionsConfig));

  auto* mock_main_manager = new Event::MockScaledRangeTimerManager();
  auto* mock_named_manager = new Event::MockScaledRangeTimerManager();
  EXPECT_CALL(*manager, createScaledRangeTimerManager)
      .WillOnce(Return(ByMove(Event::ScaledRangeTimerManagerPtr{mock_main_manager})))
      .WillOnce(Return(ByMove(Event::ScaledRangeTimerManagerPtr{mock_named_manager})));

  NiceMock<Event::MockDispatcher> mock_dispatcher;
  auto scaled_timer_manager = manager->scaledTimerFactory()(mock_dispatcher);

  manager->start();

  EXPECT_CALL(mock_dispatcher, post).WillRepeatedly([](Event::PostCb cb) { cb(); });

  EXPECT_CALL(*mock_main_manager,
              setScaleFactor(Property(&UnitFloat::value, FloatNear(0.8, 0.00001))));
  factory1_.monitor_->setPressure(0.6);
  timer_cb_();

  EXPECT_CALL(*mock_named_manager,
              setScaleFactor(Property(&UnitFloat::value, FloatNear(0.4, 0.00001))));
  factory2_.monitor_->setPressure(0.8);
  timer_cb_();
}

TEST_F(OverloadManagerImplTest, MultipleReduceTimeoutsActionsCreateTimerRouting) {
  setDispatcherExpectation();
  auto manager(createOverloadManager(kMultipleReduceTimeoutsActionsConfig));

  auto* mock_main_manager = new Event::MockScaledRangeTimerManager();
  auto* mock_named_manager = new Event::MockScaledRangeTimerManager();
  EXPECT_CALL(*manager, createScaledRangeTimerManager)
      .WillOnce(Return(ByMove(Event::ScaledRangeTimerManagerPtr{mock_main_manager})))
      .WillOnce(Return(ByMove(Event::ScaledRangeTimerManagerPtr{mock_named_manager})));

  NiceMock<Event::MockDispatcher> mock_dispatcher;
  auto scaled_timer_manager = manager->scaledTimerFactory()(mock_dispatcher);

  manager->start();

  EXPECT_CALL(mock_dispatcher, post).WillRepeatedly([](Event::PostCb cb) { cb(); });

  // Explicit-minimum timers use the main manager.
  Event::MockTimer* min_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(*mock_main_manager, createTimer_(_, _)).WillOnce(Return(min_timer));
  auto t1 =
      scaled_timer_manager->createTimer(Event::AbsoluteMinimum(std::chrono::seconds(1)), []() {});
  EXPECT_EQ(t1.get(), min_timer);

  Event::MockTimer* action_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(*mock_main_manager, createTypedTimer_(_, _)).WillOnce(Return(action_timer));
  auto t2 = scaled_timer_manager->createTimer(Event::ScaledTimerType::TransportSocketConnectTimeout,
                                              []() {});
  EXPECT_EQ(t2.get(), action_timer);

  Event::MockTimer* named_action_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(*mock_named_manager, createTypedTimer_(_, _)).WillOnce(Return(named_action_timer));
  auto t3 = scaled_timer_manager->createTimer(
      Event::ScaledTimerType::HttpDownstreamIdleConnectionTimeout, []() {});
  EXPECT_EQ(t3.get(), named_action_timer);
}

TEST_F(OverloadManagerImplTest, NamedReduceTimeoutsActionGroupsTimerTypes) {
  setDispatcherExpectation();
  auto manager(createOverloadManager(kOnlyNamedReduceTimeoutsActionConfig));

  auto* mock_main_manager = new Event::MockScaledRangeTimerManager();
  auto* mock_named_manager = new Event::MockScaledRangeTimerManager();
  EXPECT_CALL(*manager, createScaledRangeTimerManager)
      .WillOnce(Return(ByMove(Event::ScaledRangeTimerManagerPtr{mock_main_manager})))
      .WillOnce(Return(ByMove(Event::ScaledRangeTimerManagerPtr{mock_named_manager})));

  NiceMock<Event::MockDispatcher> mock_dispatcher;
  auto scaled_timer_manager = manager->scaledTimerFactory()(mock_dispatcher);

  Event::MockTimer* idle_timer = new NiceMock<Event::MockTimer>();
  Event::MockTimer* max_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(*mock_named_manager, createTypedTimer_(_, _))
      .WillOnce(Return(idle_timer))
      .WillOnce(Return(max_timer));
  auto routed_idle_timer = scaled_timer_manager->createTimer(
      Event::ScaledTimerType::HttpDownstreamIdleConnectionTimeout, []() {});
  auto routed_max_timer = scaled_timer_manager->createTimer(
      Event::ScaledTimerType::HttpDownstreamMaxConnectionTimeout, []() {});
  EXPECT_EQ(routed_idle_timer.get(), idle_timer);
  EXPECT_EQ(routed_max_timer.get(), max_timer);

  manager->start();

  EXPECT_CALL(mock_dispatcher, post).WillRepeatedly([](Event::PostCb cb) { cb(); });
  EXPECT_CALL(*mock_named_manager,
              setScaleFactor(Property(&UnitFloat::value, FloatNear(0.4, 0.00001))));
  factory1_.monitor_->setPressure(0.8);
  timer_cb_();
}

TEST_F(OverloadManagerImplTest, TwoNamedReduceTimeoutsActionsRouteAndScaleIndependently) {
  setDispatcherExpectation();
  auto manager(createOverloadManager(kTwoNamedReduceTimeoutsActionsConfig));

  auto* mock_main_manager = new Event::MockScaledRangeTimerManager();
  auto* mock_idle_manager = new Event::MockScaledRangeTimerManager();
  auto* mock_max_manager = new Event::MockScaledRangeTimerManager();
  EXPECT_CALL(*manager, createScaledRangeTimerManager(_, IsNull()))
      .WillOnce(Return(ByMove(Event::ScaledRangeTimerManagerPtr{mock_main_manager})));
  EXPECT_CALL(*manager, createScaledRangeTimerManager(_, NotNull()))
      .Times(2)
      .WillRepeatedly([mock_idle_manager, mock_max_manager](
                          Event::Dispatcher&,
                          const Event::ScaledTimerTypeMapConstSharedPtr& timer_minimums) {
        if (timer_minimums->contains(Event::ScaledTimerType::HttpDownstreamIdleConnectionTimeout)) {
          return Event::ScaledRangeTimerManagerPtr{mock_idle_manager};
        }
        ASSERT(
            timer_minimums->contains(Event::ScaledTimerType::HttpDownstreamMaxConnectionTimeout));
        return Event::ScaledRangeTimerManagerPtr{mock_max_manager};
      });

  NiceMock<Event::MockDispatcher> mock_dispatcher;
  auto scaled_timer_manager = manager->scaledTimerFactory()(mock_dispatcher);

  EXPECT_CALL(*mock_main_manager,
              setScaleFactor(Property(&UnitFloat::value, FloatNear(0.25, 0.00001))));
  EXPECT_CALL(*mock_idle_manager,
              setScaleFactor(Property(&UnitFloat::value, FloatNear(0.25, 0.00001))));
  EXPECT_CALL(*mock_max_manager,
              setScaleFactor(Property(&UnitFloat::value, FloatNear(0.25, 0.00001))));
  scaled_timer_manager->setScaleFactor(UnitFloat(0.25));

  Event::MockTimer* idle_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(*mock_idle_manager, createTypedTimer_(_, _)).WillOnce(Return(idle_timer));
  auto routed_idle_timer = scaled_timer_manager->createTimer(
      Event::ScaledTimerType::HttpDownstreamIdleConnectionTimeout, []() {});
  EXPECT_EQ(routed_idle_timer.get(), idle_timer);

  Event::MockTimer* max_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(*mock_max_manager, createTypedTimer_(_, _)).WillOnce(Return(max_timer));
  auto routed_max_timer = scaled_timer_manager->createTimer(
      Event::ScaledTimerType::HttpDownstreamMaxConnectionTimeout, []() {});
  EXPECT_EQ(routed_max_timer.get(), max_timer);

  manager->start();
  EXPECT_CALL(mock_dispatcher, post).WillRepeatedly([](Event::PostCb cb) { cb(); });

  EXPECT_CALL(*mock_idle_manager,
              setScaleFactor(Property(&UnitFloat::value, FloatNear(0.8, 0.00001))));
  factory1_.monitor_->setPressure(0.6);
  timer_cb_();

  EXPECT_CALL(*mock_max_manager,
              setScaleFactor(Property(&UnitFloat::value, FloatNear(0.4, 0.00001))));
  factory2_.monitor_->setPressure(0.8);
  timer_cb_();
}

// A scaled trigger action's thresholds must conform to scaling < saturation.
TEST_F(OverloadManagerImplTest, ScaledTriggerSaturationLessThanScalingThreshold) {
  const std::string config = R"EOF(
    resource_monitors:
      - name: "envoy.resource_monitors.fake_resource1"
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
    actions:
      - name: "envoy.overload_actions.shrink_heap"
        triggers:
          - name: "envoy.resource_monitors.fake_resource1"
            scaled:
              scaling_threshold: 0.9
              saturation_threshold: 0.8
  )EOF";

  EXPECT_THROW_WITH_REGEX(createOverloadManager(config), EnvoyException,
                          "scaling_threshold must be less than saturation_threshold.*");
}

// A scaled trigger action can't have threshold values that are equal.
TEST_F(OverloadManagerImplTest, ScaledTriggerThresholdsEqual) {
  const std::string config = R"EOF(
    resource_monitors:
      - name: "envoy.resource_monitors.fake_resource1"
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
    actions:
      - name: "envoy.overload_actions.shrink_heap"
        triggers:
          - name: "envoy.resource_monitors.fake_resource1"
            scaled:
              scaling_threshold: 0.9
              saturation_threshold: 0.9
  )EOF";

  EXPECT_THROW_WITH_REGEX(createOverloadManager(config), EnvoyException,
                          "scaling_threshold must be less than saturation_threshold.*");
}

TEST_F(OverloadManagerImplTest, UnknownActionShouldError) {
  const std::string config = R"EOF(
    resource_monitors:
      - name: "envoy.resource_monitors.fake_resource1"
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
    actions:
      - name: "envoy.overload_actions.not_a_valid_action"
        triggers:
          - name: "envoy.resource_monitors.fake_resource1"
            threshold:
              value: 0.9
  )EOF";

  EXPECT_THROW_WITH_REGEX(createOverloadManager(config), EnvoyException,
                          "Unknown Overload Manager Action .*");
}

TEST_F(OverloadManagerImplTest, UnknownTrigger) {
  const std::string config = R"EOF(
    actions:
      - name: "envoy.overload_actions.shrink_heap"
        triggers:
          - name: "envoy.resource_monitors.fake_resource1"
            threshold:
              value: 0.9
  )EOF";

  EXPECT_THROW_WITH_REGEX(createOverloadManager(config), EnvoyException,
                          "Unknown trigger resource .*");
}

TEST_F(OverloadManagerImplTest, DuplicateTrigger) {
  const std::string config = R"EOF(
    resource_monitors:
      - name: "envoy.resource_monitors.fake_resource1"
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
    actions:
      - name: "envoy.overload_actions.shrink_heap"
        triggers:
          - name: "envoy.resource_monitors.fake_resource1"
            threshold:
              value: 0.9
          - name: "envoy.resource_monitors.fake_resource1"
            threshold:
              value: 0.8
  )EOF";

  EXPECT_THROW_WITH_REGEX(createOverloadManager(config), EnvoyException, "Duplicate trigger .*");
}

TEST_F(OverloadManagerImplTest, ShouldThrowIfUsingResetStreamsWithoutBufferFactoryConfig) {
  const std::string lower_greater_than_upper_config = R"EOF(
  actions:
    - name: envoy.overload_actions.reset_high_memory_stream
  )EOF";

  EXPECT_THROW_WITH_REGEX(createOverloadManager(lower_greater_than_upper_config), EnvoyException,
                          "Overload action .* requires buffer_factory_config.");
}

TEST_F(OverloadManagerImplTest, Shutdown) {
  setDispatcherExpectation();

  auto manager(createOverloadManager(kRegularStateConfig));
  manager->start();

  EXPECT_CALL(*timer_, disableTimer());
  manager->stop();
}

TEST_F(OverloadManagerImplTest, MissingConfigTriggerType) {
  constexpr char missingTriggerTypeConfig[] = R"YAML(
  actions:
    - name: envoy.overload_actions.shrink_heap
      triggers:
        - name: envoy.resource_monitors.fake_resource1
)YAML";
  EXPECT_THROW_WITH_REGEX(createOverloadManager(missingTriggerTypeConfig), EnvoyException,
                          "action not set for trigger.*");
}

TEST_F(OverloadManagerImplTest, ProactiveResourceAllocateAndDeallocateResourceTest) {
  setDispatcherExpectation();
  auto manager(createOverloadManager(proactiveResourceConfig));
  Stats::Counter& failed_updates =
      stats_.counter("overload.envoy.resource_monitors.global_downstream_max_connections."
                     "failed_updates");
  Stats::Gauge& pressure =
      stats_.gauge("overload.envoy.resource_monitors.global_downstream_max_connections.pressure",
                   Stats::Gauge::ImportMode::NeverImport);

  manager->start();
  EXPECT_TRUE(manager->getThreadLocalOverloadState().isResourceMonitorEnabled(
      OverloadProactiveResourceName::GlobalDownstreamMaxConnections));
  bool resource_allocated = manager->getThreadLocalOverloadState().tryAllocateResource(
      Server::OverloadProactiveResourceName::GlobalDownstreamMaxConnections, 1);
  EXPECT_TRUE(resource_allocated);

  EXPECT_EQ(pressure.value(), 0);
  timer_cb_();
  EXPECT_EQ(pressure.value(), 33);

  auto monitor = manager->getThreadLocalOverloadState().getProactiveResourceMonitorForTest(
      Server::OverloadProactiveResourceName::GlobalDownstreamMaxConnections);
  EXPECT_NE(std::nullopt, monitor);
  EXPECT_EQ(1, monitor->currentResourceUsage());
  resource_allocated = manager->getThreadLocalOverloadState().tryAllocateResource(
      Server::OverloadProactiveResourceName::GlobalDownstreamMaxConnections, 3);
  EXPECT_FALSE(resource_allocated);
  EXPECT_EQ(1, failed_updates.value());

  bool resource_deallocated = manager->getThreadLocalOverloadState().tryDeallocateResource(
      Server::OverloadProactiveResourceName::GlobalDownstreamMaxConnections, 1);
  EXPECT_TRUE(resource_deallocated);
  EXPECT_DEATH(manager->getThreadLocalOverloadState().tryDeallocateResource(
                   Server::OverloadProactiveResourceName::GlobalDownstreamMaxConnections, 1),
               ".*Cannot deallocate resource, current resource usage is lower than decrement.*");
  manager->stop();
}

// Test that proactive monitors trigger the configured actions when they reach the threshold.
TEST_F(OverloadManagerImplTest, ProactiveResourceTriggers) {
  setDispatcherExpectation();

  auto manager(createOverloadManager(proactiveResourceConfig));
  bool is_active = false;
  manager->registerForAction("envoy.overload_actions.shrink_heap", dispatcher_,
                             [&](OverloadActionState state) { is_active = state.isSaturated(); });

  manager->start();

  // Trigger threshold is 50%, max is 3.

  ASSERT_TRUE(factory5_.monitor_->tryAllocateResource(1));
  timer_cb_();
  EXPECT_FALSE(is_active);

  ASSERT_TRUE(factory5_.monitor_->tryAllocateResource(1));
  timer_cb_();
  EXPECT_TRUE(is_active);

  ASSERT_TRUE(factory5_.monitor_->tryDeallocateResource(1));
  timer_cb_();
  EXPECT_FALSE(is_active);

  manager->stop();
}

class OverloadManagerSimulatedTimeTest : public OverloadManagerImplTest,
                                         public Envoy::Event::TestUsingSimulatedTime {};

TEST_F(OverloadManagerSimulatedTimeTest, RefreshLoopDelay) {
  setDispatcherExpectation();
  auto manager(createOverloadManager(kRegularStateConfig));
  manager->start();

  simTime().advanceTimeWait(Envoy::Seconds(1));

  timer_cb_();

  // Check the first reading
  const std::vector<uint64_t> first_reading =
      stats_.histogramValues("overload.refresh_interval_delay", false);
  EXPECT_EQ(first_reading.size(), 1);
  EXPECT_EQ(first_reading[0], 1000);

  simTime().advanceTimeWait(Envoy::Seconds(2));

  timer_cb_();

  // Check the second reading
  const std::vector<uint64_t> second_reading =
      stats_.histogramValues("overload.refresh_interval_delay", false);
  EXPECT_EQ(second_reading.size(), 2);
  EXPECT_EQ(second_reading[1], 2000);

  manager->stop();
}

class OverloadManagerLoadShedPointImplTest : public OverloadManagerImplTest {};

TEST_F(OverloadManagerLoadShedPointImplTest, DuplicateLoadShedPoints) {
  const std::string config = R"EOF(
    loadshed_points:
      - name: "envoy.load_shed_point.dummy_point"
      - name: "envoy.load_shed_point.dummy_point"
  )EOF";

  EXPECT_THROW_WITH_REGEX(createOverloadManager(config), EnvoyException,
                          "Duplicate loadshed point .*");
}

TEST_F(OverloadManagerLoadShedPointImplTest, UnknownResource) {
  const std::string config = R"EOF(
    loadshed_points:
      - name: "envoy.load_shed_point.dummy_point"
        triggers:
          - name: "envoy.resource_monitors.unknown_resource"
            threshold:
              value: 0.9
  )EOF";

  EXPECT_THROW_WITH_REGEX(createOverloadManager(config), EnvoyException,
                          "Unknown trigger resource .* for loadshed point .*");
}

TEST_F(OverloadManagerLoadShedPointImplTest, ThrowsIfDuplicateTrigger) {
  const std::string config = R"EOF(
    resource_monitors:
      - name: envoy.resource_monitors.fake_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
    loadshed_points:
      - name: "envoy.load_shed_point.dummy_point"
        triggers:
          - name: "envoy.resource_monitors.fake_resource1"
            threshold:
              value: 0.9
          - name: "envoy.resource_monitors.fake_resource1"
            threshold:
              value: 0.7
  )EOF";

  EXPECT_THROW_WITH_REGEX(createOverloadManager(config), EnvoyException,
                          "Duplicate trigger resource for LoadShedPoint .*");
}

TEST_F(OverloadManagerLoadShedPointImplTest, ReturnsNullIfNonExistentLoadShedPointRequested) {
  setDispatcherExpectation();
  const std::string config = R"EOF(
    resource_monitors:
      - name: envoy.resource_monitors.fake_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
    loadshed_points:
      - name: "test_point"
        triggers:
          - name: "envoy.resource_monitors.fake_resource1"
            threshold:
              value: 0.9
  )EOF";

  auto manager{createOverloadManager(config)};
  manager->start();
  LoadShedPoint* point = manager->getLoadShedPoint("non_existent_point");
  EXPECT_EQ(point, nullptr);
}

TEST_F(OverloadManagerLoadShedPointImplTest, PointUsesTriggerToDetermineWhetherToLoadShed) {
  setDispatcherExpectation();
  const std::string config = R"EOF(
    resource_monitors:
      - name: envoy.resource_monitors.fake_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
    loadshed_points:
      - name: "test_point"
        triggers:
          - name: "envoy.resource_monitors.fake_resource1"
            threshold:
              value: 0.9
  )EOF";

  auto manager{createOverloadManager(config)};
  manager->start();

  LoadShedPoint* point = manager->getLoadShedPoint("test_point");
  ASSERT_NE(point, nullptr);

  Stats::Gauge& scale_percent =
      stats_.gauge("overload.test_point.scale_percent", Stats::Gauge::ImportMode::Accumulate);

  EXPECT_EQ(0, scale_percent.value());
  EXPECT_FALSE(point->shouldShedLoad());

  factory1_.monitor_->setPressure(0.65);
  timer_cb_();
  EXPECT_EQ(0, scale_percent.value());
  EXPECT_FALSE(point->shouldShedLoad());

  factory1_.monitor_->setPressure(0.95);
  timer_cb_();
  EXPECT_TRUE(point->shouldShedLoad());
  EXPECT_EQ(100, scale_percent.value());

  factory1_.monitor_->setPressure(0.7);
  timer_cb_();
  EXPECT_FALSE(point->shouldShedLoad());
  EXPECT_EQ(0, scale_percent.value());
}

TEST_F(OverloadManagerLoadShedPointImplTest, TriggerLoadShedCunterTest) {
  setDispatcherExpectation();
  const std::string config = R"EOF(
    resource_monitors:
      - name: envoy.resource_monitors.fake_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
    loadshed_points:
      - name: "test_point"
        triggers:
          - name: "envoy.resource_monitors.fake_resource1"
            scaled:
              scaling_threshold: 0.8
              saturation_threshold: 0.9
  )EOF";

  auto manager{createOverloadManager(config)};
  manager->start();

  LoadShedPoint* point = manager->getLoadShedPoint("test_point");
  ASSERT_NE(point, nullptr);

  Stats::Counter& shed_load_count = stats_.counter("overload.test_point.shed_load_count");

  EXPECT_EQ(0, shed_load_count.value());
  EXPECT_FALSE(point->shouldShedLoad());

  factory1_.monitor_->setPressure(0.65);
  timer_cb_();
  EXPECT_EQ(0, shed_load_count.value());
  EXPECT_FALSE(point->shouldShedLoad());

  factory1_.monitor_->setPressure(0.95);
  timer_cb_();
  EXPECT_TRUE(point->shouldShedLoad());
  EXPECT_EQ(1, shed_load_count.value());

  factory1_.monitor_->setPressure(0.85);
  timer_cb_();
  if (point->shouldShedLoad()) {
    EXPECT_EQ(2, shed_load_count.value());
  } else {
    EXPECT_EQ(1, shed_load_count.value());
  }
}

TEST_F(OverloadManagerLoadShedPointImplTest, PointWithMultipleTriggers) {
  setDispatcherExpectation();
  const std::string config = R"EOF(
    resource_monitors:
      - name: envoy.resource_monitors.fake_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
      - name: envoy.resource_monitors.fake_resource2
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Timestamp
    loadshed_points:
      - name: "test_point"
        triggers:
          - name: "envoy.resource_monitors.fake_resource1"
            threshold:
              value: 0.9
          - name: "envoy.resource_monitors.fake_resource2"
            scaled:
              scaling_threshold: 0.5
              saturation_threshold: 1.0
  )EOF";

  auto manager{createOverloadManager(config)};
  manager->start();

  LoadShedPoint* point = manager->getLoadShedPoint("test_point");
  ASSERT_NE(point, nullptr);

  Stats::Gauge& scale_percent =
      stats_.gauge("overload.test_point.scale_percent", Stats::Gauge::ImportMode::Accumulate);

  EXPECT_FALSE(point->shouldShedLoad());
  EXPECT_EQ(0, scale_percent.value());

  factory1_.monitor_->setPressure(0.95);
  timer_cb_();
  EXPECT_TRUE(point->shouldShedLoad());
  EXPECT_EQ(100, scale_percent.value());

  factory2_.monitor_->setPressure(0.75);
  timer_cb_();
  EXPECT_TRUE(point->shouldShedLoad());
  EXPECT_EQ(100, scale_percent.value());

  // shouldCheckLoad is now random since we're using a
  // scaling trigger that is now the highest activated trigger.
  // As such just check the scaling percent.
  factory1_.monitor_->setPressure(0.75);
  timer_cb_();
  EXPECT_EQ(50, scale_percent.value());

  factory2_.monitor_->setPressure(0.45);
  timer_cb_();
  EXPECT_FALSE(point->shouldShedLoad());
  EXPECT_EQ(0, scale_percent.value());
}

// Tests that compared to OverloadManagerActions that are posted with fixed
// OverloadState, the LoadShedPoint uses the most current reading.
TEST_F(OverloadManagerLoadShedPointImplTest, LoadShedPointShouldUseCurrentReading) {
  setDispatcherExpectation();
  const std::string config = R"EOF(
    resource_monitors:
      - name: envoy.resource_monitors.fake_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
    loadshed_points:
      - name: "test_point"
        triggers:
          - name: "envoy.resource_monitors.fake_resource1"
            scaled:
              scaling_threshold: 0.5
              saturation_threshold: 1.0
    actions:
      - name: envoy.overload_actions.shrink_heap
        triggers:
          - name: envoy.resource_monitors.fake_resource1
            scaled:
              scaling_threshold: 0.5
              saturation_threshold: 1.0
  )EOF";

  auto manager{createOverloadManager(config)};

  Event::DispatcherPtr other_dispatcher{api_->allocateDispatcher("other_dispatcher")};
  std::vector<UnitFloat> overload_action_states;

  manager->registerForAction(
      "envoy.overload_actions.shrink_heap", *other_dispatcher,
      [&](OverloadActionState state) { overload_action_states.push_back(state.value()); });
  manager->start();

  LoadShedPoint* point = manager->getLoadShedPoint("test_point");
  ASSERT_NE(point, nullptr);

  factory1_.monitor_->setPressure(1.0f);
  other_dispatcher->post([&point]() { EXPECT_FALSE(point->shouldShedLoad()); });
  timer_cb_();

  // The pressure change should be propagated to the LoadShedPoint but not
  // the Overload Action.
  factory1_.monitor_->setPressure(0);
  other_dispatcher->post([&point]() { EXPECT_FALSE(point->shouldShedLoad()); });
  timer_cb_();

  other_dispatcher->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(overload_action_states[0], UnitFloat(1));
}

TEST_F(OverloadManagerLoadShedPointImplTest, SynchronousFeedbackResourceMonitorCreationFailure) {
  sf_factory1_.status_ = absl::InternalError("sf_creation_error");
  const std::string config = R"EOF(
    resource_monitors:
      - name: envoy.resource_monitors.fake_synchronous_feedback_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.DoubleValue
  )EOF";

  EXPECT_THROW_WITH_REGEX(createOverloadManager(config), EnvoyException, "sf_creation_error");
}

TEST_F(OverloadManagerLoadShedPointImplTest, DuplicateSynchronousFeedbackResourceMonitor) {
  const std::string config = R"EOF(
    resource_monitors:
      - name: envoy.resource_monitors.fake_synchronous_feedback_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.DoubleValue
      - name: envoy.resource_monitors.fake_synchronous_feedback_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.DoubleValue
  )EOF";

  EXPECT_THROW_WITH_REGEX(createOverloadManager(config), EnvoyException,
                          "Duplicate resource monitor .*");
}

TEST_F(OverloadManagerLoadShedPointImplTest,
       DuplicateRegularAndSynchronousFeedbackResourceMonitor) {
  // Regular monitor first, then synchronous feedback monitor with the same name.
  const std::string config_regular_first = R"EOF(
    resource_monitors:
      - name: envoy.resource_monitors.fake_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
      - name: envoy.resource_monitors.fake_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.DoubleValue
  )EOF";
  EXPECT_THROW_WITH_REGEX(createOverloadManager(config_regular_first), EnvoyException,
                          "Duplicate resource monitor envoy.resource_monitors.fake_resource1");

  // Synchronous feedback monitor first, then regular monitor with the same name.
  const std::string config_synchronous_feedback_first = R"EOF(
    resource_monitors:
      - name: envoy.resource_monitors.fake_synchronous_feedback_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.DoubleValue
      - name: envoy.resource_monitors.fake_synchronous_feedback_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
  )EOF";
  EXPECT_THROW_WITH_REGEX(
      createOverloadManager(config_synchronous_feedback_first), EnvoyException,
      "Duplicate resource monitor envoy.resource_monitors.fake_synchronous_feedback_resource1");
}

TEST_F(OverloadManagerLoadShedPointImplTest,
       SynchronousFeedbackResourceMonitorWithOverloadActionAndStats) {
  setDispatcherExpectation();
  const std::string config = R"EOF(
    resource_monitors:
      - name: envoy.resource_monitors.fake_synchronous_feedback_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.DoubleValue
    loadshed_points:
      - name: "test_point"
        triggers:
          - name: "envoy.resource_monitors.fake_synchronous_feedback_resource1"
            threshold:
              value: 0.9
    actions:
      - name: envoy.overload_actions.stop_accepting_requests
        triggers:
          - name: envoy.resource_monitors.fake_synchronous_feedback_resource1
            threshold:
              value: 0.9
  )EOF";

  auto manager{createOverloadManager(config)};

  Event::DispatcherPtr other_dispatcher{api_->allocateDispatcher("other_dispatcher")};
  std::vector<UnitFloat> overload_action_states;
  manager->registerForAction(
      "envoy.overload_actions.stop_accepting_requests", *other_dispatcher,
      [&](OverloadActionState state) { overload_action_states.push_back(state.value()); });
  manager->start();

  ASSERT_NE(sf_factory1_.monitor_, nullptr);
  LoadShedPoint* point = manager->getLoadShedPoint("test_point");
  ASSERT_NE(point, nullptr);

  Stats::Gauge& pressure_gauge =
      stats_.gauge("overload.envoy.resource_monitors.fake_synchronous_feedback_resource1.pressure",
                   Stats::Gauge::ImportMode::NeverImport);
  Stats::Gauge& scale_percent =
      stats_.gauge("overload.test_point.scale_percent", Stats::Gauge::ImportMode::Accumulate);

  // 1. Periodic timer poll updates pressure gauge and triggers OverloadAction, while
  // LoadShedPoint synchronous feedback triggers are not mutated by periodic main-thread updates.
  EXPECT_CALL(*sf_factory1_.monitor_, getResourceUsage()).WillOnce(Return(ResourceUsage{0.95}));
  timer_cb_();
  other_dispatcher->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(95, pressure_gauge.value());
  EXPECT_EQ(0, scale_percent.value());
  ASSERT_EQ(1, overload_action_states.size());
  EXPECT_EQ(UnitFloat(1), overload_action_states[0]);

  // 2. Even though periodic state was 0.95, hot-path shouldShedLoad() queries instantaneous
  // getResourceUsage() without being stuck on stale periodic state.
  EXPECT_CALL(*sf_factory1_.monitor_, getResourceUsage()).WillOnce(Return(ResourceUsage{0.20}));
  EXPECT_CALL(*sf_factory1_.monitor_, onLoadAccepted("test_point"));
  EXPECT_FALSE(point->shouldShedLoad());

  // Exercise base class default no-op onLoadAccepted.
  sf_factory1_.monitor_->SynchronousFeedbackResourceMonitor::onLoadAccepted("test_point");
}

TEST_F(OverloadManagerLoadShedPointImplTest, SynchronousFeedbackResourceMonitorThresholdTrigger) {
  const std::string config = R"EOF(
    resource_monitors:
      - name: envoy.resource_monitors.fake_synchronous_feedback_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.DoubleValue
    loadshed_points:
      - name: "test_point"
        triggers:
          - name: "envoy.resource_monitors.fake_synchronous_feedback_resource1"
            threshold:
              value: 0.9
  )EOF";

  auto manager{createOverloadManager(config)};
  manager->start();

  ASSERT_NE(sf_factory1_.monitor_, nullptr);
  LoadShedPoint* point = manager->getLoadShedPoint("test_point");
  ASSERT_NE(point, nullptr);

  Stats::Gauge& scale_percent =
      stats_.gauge("overload.test_point.scale_percent", Stats::Gauge::ImportMode::Accumulate);
  Stats::Counter& shed_load_count = stats_.counter("overload.test_point.shed_load_count");

  // Pressure below threshold: shouldShedLoad() returns false, onLoadAccepted() is called.
  EXPECT_CALL(*sf_factory1_.monitor_, getResourceUsage()).WillOnce(Return(ResourceUsage{0.5}));
  EXPECT_CALL(*sf_factory1_.monitor_, onLoadAccepted("test_point"));
  EXPECT_FALSE(point->shouldShedLoad());
  EXPECT_EQ(0, shed_load_count.value());
  EXPECT_EQ(0, scale_percent.value());

  // Pressure above threshold: shouldShedLoad() returns true, onLoadAccepted() is NOT called.
  EXPECT_CALL(*sf_factory1_.monitor_, getResourceUsage()).WillOnce(Return(ResourceUsage{0.95}));
  EXPECT_CALL(*sf_factory1_.monitor_, onLoadAccepted(_)).Times(0);
  EXPECT_TRUE(point->shouldShedLoad());
  EXPECT_EQ(1, shed_load_count.value());
  EXPECT_EQ(0, scale_percent.value());
}

TEST_F(OverloadManagerLoadShedPointImplTest, RuntimeThresholdForSynchronousFeedback) {
  auto manager = createOverloadManager(R"EOF(
    resource_monitors:
      - name: envoy.resource_monitors.fake_synchronous_feedback_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.DoubleValue
    loadshed_points:
      - name: test_point
        triggers:
          - name: envoy.resource_monitors.fake_synchronous_feedback_resource1
            threshold:
              value: 0.9
              runtime_key: overload.test.threshold
  )EOF");
  EXPECT_CALL(runtime_.snapshot_, getDouble("overload.test.threshold", _)).WillOnce(Return(0.75));
  manager->start();
  auto* point = manager->getLoadShedPoint("test_point");
  ASSERT_NE(point, nullptr);

  EXPECT_CALL(*sf_factory1_.monitor_, getResourceUsage()).WillOnce(Return(ResourceUsage{0.75}));
  EXPECT_TRUE(point->shouldShedLoad());

  EXPECT_CALL(runtime_.snapshot_, getDouble("overload.test.threshold", _));
  runtime_.update_callbacks_.runCallbacks();
  EXPECT_CALL(*sf_factory1_.monitor_, getResourceUsage()).WillOnce(Return(ResourceUsage{0.75}));
  EXPECT_CALL(*sf_factory1_.monitor_, onLoadAccepted("test_point"));
  EXPECT_FALSE(point->shouldShedLoad());

  manager->stop();
  EXPECT_CALL(runtime_, snapshot()).Times(0);
  runtime_.update_callbacks_.runCallbacks();
  EXPECT_CALL(*sf_factory1_.monitor_, getResourceUsage()).WillOnce(Return(ResourceUsage{0.75}));
  EXPECT_CALL(*sf_factory1_.monitor_, onLoadAccepted("test_point"));
  EXPECT_FALSE(point->shouldShedLoad());
}

TEST_F(OverloadManagerLoadShedPointImplTest, SharedRuntimeThresholdForSampledTriggers) {
  setDispatcherExpectation();
  auto manager = createOverloadManager(R"EOF(
    resource_monitors:
      - name: envoy.resource_monitors.fake_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
    actions:
      - name: envoy.overload_actions.stop_accepting_requests
        triggers:
          - name: envoy.resource_monitors.fake_resource1
            threshold:
              value: 0.9
              runtime_key: overload.test.threshold
    loadshed_points:
      - name: test_point
        triggers:
          - name: envoy.resource_monitors.fake_resource1
            threshold:
              value: 0.5
              runtime_key: overload.test.threshold
  )EOF");
  EXPECT_CALL(runtime_.snapshot_, getDouble("overload.test.threshold", _)).WillOnce(Return(1.0));
  manager->start();
  const auto& action_state = manager->getThreadLocalOverloadState().getState(
      "envoy.overload_actions.stop_accepting_requests");
  auto* point = manager->getLoadShedPoint("test_point");
  ASSERT_NE(point, nullptr);
  factory1_.monitor_->setPressure(0.75);
  timer_cb_();
  EXPECT_FALSE(action_state.isSaturated());
  EXPECT_FALSE(point->shouldShedLoad());

  EXPECT_CALL(runtime_.snapshot_, getDouble("overload.test.threshold", _)).WillOnce(Return(0.0));
  runtime_.update_callbacks_.runCallbacks();
  EXPECT_FALSE(action_state.isSaturated());
  EXPECT_FALSE(point->shouldShedLoad());
  timer_cb_();
  EXPECT_TRUE(action_state.isSaturated());
  EXPECT_TRUE(point->shouldShedLoad());

  for (const double invalid : {-0.25, 1.25, std::numeric_limits<double>::infinity(),
                               std::numeric_limits<double>::quiet_NaN()}) {
    EXPECT_CALL(runtime_.snapshot_, getDouble("overload.test.threshold", _))
        .WillOnce(Return(invalid));
    runtime_.update_callbacks_.runCallbacks();
    timer_cb_();
    EXPECT_FALSE(action_state.isSaturated());
    EXPECT_TRUE(point->shouldShedLoad());
  }
}

TEST_F(OverloadManagerLoadShedPointImplTest,
       SynchronousFeedbackResourceMonitorScaledTriggerAndBernoulli) {
  StrictMock<Random::MockRandomGenerator> mock_random;
  api_ = Api::createApiForTest(stats_, mock_random);

  const std::string config = R"EOF(
    resource_monitors:
      - name: envoy.resource_monitors.fake_synchronous_feedback_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.DoubleValue
    loadshed_points:
      - name: "test_point"
        triggers:
          - name: "envoy.resource_monitors.fake_synchronous_feedback_resource1"
            scaled:
              scaling_threshold: 0.5
              saturation_threshold: 1.0
  )EOF";

  auto manager{createOverloadManager(config)};
  manager->start();

  ASSERT_NE(sf_factory1_.monitor_, nullptr);
  LoadShedPoint* point = manager->getLoadShedPoint("test_point");
  ASSERT_NE(point, nullptr);

  Stats::Counter& shed_load_count = stats_.counter("overload.test_point.shed_load_count");

  // 1. Pressure <= scaling_threshold (0.4): probability is 0, load accepted without random call.
  EXPECT_CALL(*sf_factory1_.monitor_, getResourceUsage()).WillOnce(Return(ResourceUsage{0.4}));
  EXPECT_CALL(*sf_factory1_.monitor_, onLoadAccepted("test_point"));
  EXPECT_FALSE(point->shouldShedLoad());
  EXPECT_EQ(0, shed_load_count.value());

  // 2. Pressure >= saturation_threshold (1.0): probability is 1.0, load shed immediately without
  // random call or onLoadAccepted().
  EXPECT_CALL(*sf_factory1_.monitor_, getResourceUsage()).WillOnce(Return(ResourceUsage{1.0}));
  EXPECT_CALL(*sf_factory1_.monitor_, onLoadAccepted(_)).Times(0);
  EXPECT_TRUE(point->shouldShedLoad());
  EXPECT_EQ(1, shed_load_count.value());

  // 3. Pressure in scaling range (0.75 -> probability 0.5), bernoulli returns true.
  EXPECT_CALL(*sf_factory1_.monitor_, getResourceUsage()).WillOnce(Return(ResourceUsage{0.75}));
  EXPECT_CALL(mock_random, random()).WillOnce(Return(0));
  EXPECT_CALL(*sf_factory1_.monitor_, onLoadAccepted(_)).Times(0);
  EXPECT_TRUE(point->shouldShedLoad());
  EXPECT_EQ(2, shed_load_count.value());

  // 4. Pressure in scaling range (0.75 -> probability 0.5), bernoulli returns false.
  EXPECT_CALL(*sf_factory1_.monitor_, getResourceUsage()).WillOnce(Return(ResourceUsage{0.75}));
  EXPECT_CALL(mock_random, random()).WillOnce(Return(Random::RandomGenerator::max()));
  EXPECT_CALL(*sf_factory1_.monitor_, onLoadAccepted("test_point"));
  EXPECT_FALSE(point->shouldShedLoad());
  EXPECT_EQ(2, shed_load_count.value());
}

TEST_F(OverloadManagerLoadShedPointImplTest,
       SynchronousFeedbackResourceMonitorMaxWithAsyncProbability) {
  setDispatcherExpectation();
  const std::string config = R"EOF(
    resource_monitors:
      - name: envoy.resource_monitors.fake_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
      - name: envoy.resource_monitors.fake_synchronous_feedback_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.DoubleValue
    loadshed_points:
      - name: "test_point"
        triggers:
          - name: "envoy.resource_monitors.fake_resource1"
            scaled:
              scaling_threshold: 0.5
              saturation_threshold: 1.0
          - name: "envoy.resource_monitors.fake_synchronous_feedback_resource1"
            scaled:
              scaling_threshold: 0.5
              saturation_threshold: 1.0
  )EOF";

  auto manager{createOverloadManager(config)};
  manager->start();

  ASSERT_NE(sf_factory1_.monitor_, nullptr);
  LoadShedPoint* point = manager->getLoadShedPoint("test_point");
  ASSERT_NE(point, nullptr);

  // Set async pressure to 1.0 so probability_shed_load_ becomes 1.0.
  factory1_.monitor_->setPressure(1.0);
  EXPECT_CALL(*sf_factory1_.monitor_, getResourceUsage()).WillOnce(Return(ResourceUsage{0.0}));
  timer_cb_();

  // Even when synchronous feedback pressure is 0.0, probability = std::max(1.0f, 0.0f) = 1.0f, so
  // load is shed.
  EXPECT_CALL(*sf_factory1_.monitor_, getResourceUsage()).WillOnce(Return(ResourceUsage{0.0}));
  EXPECT_CALL(*sf_factory1_.monitor_, onLoadAccepted(_)).Times(0);
  EXPECT_TRUE(point->shouldShedLoad());
}

TEST_F(OverloadManagerLoadShedPointImplTest, MultipleSynchronousFeedbackResourceMonitors) {
  const std::string config = R"EOF(
    resource_monitors:
      - name: envoy.resource_monitors.fake_synchronous_feedback_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.DoubleValue
      - name: envoy.resource_monitors.fake_synchronous_feedback_resource2
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Int64Value
    loadshed_points:
      - name: "test_point"
        triggers:
          - name: "envoy.resource_monitors.fake_synchronous_feedback_resource1"
            threshold:
              value: 0.9
          - name: "envoy.resource_monitors.fake_synchronous_feedback_resource2"
            scaled:
              scaling_threshold: 0.5
              saturation_threshold: 1.0
  )EOF";

  auto manager{createOverloadManager(config)};
  manager->start();

  ASSERT_NE(sf_factory1_.monitor_, nullptr);
  ASSERT_NE(sf_factory2_.monitor_, nullptr);
  LoadShedPoint* point = manager->getLoadShedPoint("test_point");
  ASSERT_NE(point, nullptr);

  // Both monitors report low pressure -> load accepted, onLoadAccepted() called on BOTH.
  EXPECT_CALL(*sf_factory1_.monitor_, getResourceUsage()).WillOnce(Return(ResourceUsage{0.1}));
  EXPECT_CALL(*sf_factory2_.monitor_, getResourceUsage()).WillOnce(Return(ResourceUsage{0.2}));
  EXPECT_CALL(*sf_factory1_.monitor_, onLoadAccepted("test_point"));
  EXPECT_CALL(*sf_factory2_.monitor_, onLoadAccepted("test_point"));
  EXPECT_FALSE(point->shouldShedLoad());

  // Monitor 2 reports saturated pressure -> load shed, onLoadAccepted() called on NEITHER.
  EXPECT_CALL(*sf_factory1_.monitor_, getResourceUsage()).WillOnce(Return(ResourceUsage{0.1}));
  EXPECT_CALL(*sf_factory2_.monitor_, getResourceUsage()).WillOnce(Return(ResourceUsage{1.0}));
  EXPECT_CALL(*sf_factory1_.monitor_, onLoadAccepted(_)).Times(0);
  EXPECT_CALL(*sf_factory2_.monitor_, onLoadAccepted(_)).Times(0);
  EXPECT_TRUE(point->shouldShedLoad());
}

TEST_F(OverloadManagerLoadShedPointImplTest, SynchronousFeedbackResourceMonitorSafeAfterStop) {
  setDispatcherExpectation();
  const std::string config = R"EOF(
    resource_monitors:
      - name: envoy.resource_monitors.fake_synchronous_feedback_resource1
        typed_config:
          "@type": type.googleapis.com/google.protobuf.DoubleValue
    loadshed_points:
      - name: "test_point"
        triggers:
          - name: "envoy.resource_monitors.fake_synchronous_feedback_resource1"
            threshold:
              value: 0.9
  )EOF";

  auto manager{createOverloadManager(config)};
  manager->start();

  ASSERT_NE(sf_factory1_.monitor_, nullptr);
  LoadShedPoint* point = manager->getLoadShedPoint("test_point");
  ASSERT_NE(point, nullptr);

  EXPECT_CALL(*timer_, disableTimer());
  manager->stop();

  // Worker threads may still invoke shouldShedLoad() after overload_manager_->stop()
  // before workers are stopped; verify the monitor remains alive.
  EXPECT_CALL(*sf_factory1_.monitor_, getResourceUsage()).WillOnce(Return(ResourceUsage{0.5}));
  EXPECT_CALL(*sf_factory1_.monitor_, onLoadAccepted("test_point"));
  EXPECT_FALSE(point->shouldShedLoad());
}

TEST(TriggerTest, EvaluateIsStateless) {
  RuntimeThresholds runtime_thresholds;
  envoy::config::overload::v3::Trigger threshold_config;
  threshold_config.set_name("test_threshold");
  threshold_config.mutable_threshold()->set_value(0.8);
  auto threshold_trigger = createTriggerFromConfig(threshold_config, runtime_thresholds);
  ASSERT_TRUE(threshold_trigger.ok());
  EXPECT_EQ(OverloadActionState::inactive().value(), (*threshold_trigger)->actionState().value());
  EXPECT_EQ(OverloadActionState::saturated().value(), (*threshold_trigger)->evaluate(0.85).value());
  // Calling evaluate() does not mutate actionState().
  EXPECT_EQ(OverloadActionState::inactive().value(), (*threshold_trigger)->actionState().value());

  envoy::config::overload::v3::Trigger scaled_config;
  scaled_config.set_name("test_scaled");
  scaled_config.mutable_scaled()->set_scaling_threshold(0.5);
  scaled_config.mutable_scaled()->set_saturation_threshold(0.9);
  auto scaled_trigger = createTriggerFromConfig(scaled_config, runtime_thresholds);
  ASSERT_TRUE(scaled_trigger.ok());
  EXPECT_EQ(OverloadActionState::inactive().value(), (*scaled_trigger)->actionState().value());
  EXPECT_EQ(UnitFloat(0.5f), (*scaled_trigger)->evaluate(0.7).value());
  EXPECT_EQ(OverloadActionState::saturated().value(), (*scaled_trigger)->evaluate(0.95).value());
  // Calling evaluate() does not mutate actionState().
  EXPECT_EQ(OverloadActionState::inactive().value(), (*scaled_trigger)->actionState().value());
}

TEST(TriggerTest, RejectsRuntimeFeatureKey) {
  RuntimeThresholds runtime_thresholds;
  envoy::config::overload::v3::Trigger config;
  config.mutable_threshold()->set_runtime_key("envoy.reloadable_features.test_feature_false");
  EXPECT_EQ(absl::StatusCode::kInvalidArgument,
            createTriggerFromConfig(config, runtime_thresholds).status().code());
}

} // namespace
} // namespace Server
} // namespace Envoy
