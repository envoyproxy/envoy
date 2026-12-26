#include "source/server/overload_manager_impl.h"

#include <chrono>
#include <vector>

#include "envoy/common/exception.h"
#include "envoy/config/overload/v3/overload.pb.h"
#include "envoy/config/overload/v3/overload.pb.validate.h"
#include "envoy/stats/scope.h"

#include "source/common/common/fmt.h"
#include "source/common/config/utility.h"
#include "source/common/event/scaled_range_timer_manager_impl.h"
#include "source/common/protobuf/utility.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/stats/symbol_table.h"
#include "source/server/resource_monitor_config_impl.h"

#include "absl/container/flat_hash_set.h"
#include "absl/container/node_hash_map.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"

namespace Envoy {
namespace Server {
namespace {

constexpr absl::string_view ReservedOverloadActionNamePrefix = "envoy.overload_actions.";
constexpr double NoRuntimeThreshold = -1.0;

class ThresholdTriggerImpl final : public Trigger {
public:
  ThresholdTriggerImpl(double threshold, const std::atomic<double>* runtime_threshold)
      : threshold_(threshold), runtime_threshold_(runtime_threshold),
        state_(OverloadActionState::inactive()) {}

  OverloadActionState evaluate(double value) const override {
    double threshold = threshold_;
    if (runtime_threshold_ != nullptr) {
      const double override_value = runtime_threshold_->load(std::memory_order_relaxed);
      if (override_value != NoRuntimeThreshold) {
        threshold = override_value;
      }
    }
    return value >= threshold ? OverloadActionState::saturated() : OverloadActionState::inactive();
  }

  bool updateValue(double value) override {
    const OverloadActionState state = actionState();
    state_ = evaluate(value);
    // This is a floating point comparison, though state_ is always either
    // saturated or inactive so there's no risk due to floating point precision.
    return state.value() != actionState().value();
  }

  OverloadActionState actionState() const override { return state_; }

private:
  const double threshold_;
  const std::atomic<double>* const runtime_threshold_;
  OverloadActionState state_;
};

class ScaledTriggerImpl final : public Trigger {
public:
  static absl::StatusOr<std::unique_ptr<ScaledTriggerImpl>>
  create(const envoy::config::overload::v3::ScaledTrigger& config) {
    if (config.scaling_threshold() >= config.saturation_threshold()) {
      return absl::InvalidArgumentError("scaling_threshold must be less than saturation_threshold");
    }
    return std::unique_ptr<ScaledTriggerImpl>(new ScaledTriggerImpl(config));
  }

  OverloadActionState evaluate(double value) const override {
    if (value <= scaling_threshold_) {
      return OverloadActionState::inactive();
    } else if (value >= saturated_threshold_) {
      return OverloadActionState::saturated();
    } else {
      return OverloadActionState(
          UnitFloat((value - scaling_threshold_) / (saturated_threshold_ - scaling_threshold_)));
    }
  }

  bool updateValue(double value) override {
    const OverloadActionState old_state = actionState();
    state_ = evaluate(value);
    // All values of state_ are produced via this same code path. Even if
    // old_state and state_ should be approximately equal, there's no harm in
    // signaling for a small change if they're not float::operator== equal.
    return state_.value() != old_state.value();
  }

  OverloadActionState actionState() const override { return state_; }

private:
  ScaledTriggerImpl(const envoy::config::overload::v3::ScaledTrigger& config)
      : scaling_threshold_(config.scaling_threshold()),
        saturated_threshold_(config.saturation_threshold()),
        state_(OverloadActionState::inactive()) {}

  const double scaling_threshold_;
  const double saturated_threshold_;
  OverloadActionState state_;
};

} // namespace

absl::StatusOr<TriggerPtr>
createTriggerFromConfig(const envoy::config::overload::v3::Trigger& trigger_config,
                        RuntimeThresholds& runtime_thresholds) {
  TriggerPtr trigger;

  switch (trigger_config.trigger_oneof_case()) {
  case envoy::config::overload::v3::Trigger::TriggerOneofCase::kThreshold: {
    const auto& threshold = trigger_config.threshold();
    const auto& key = threshold.runtime_key();
    if (Runtime::hasRuntimePrefix(key) || Runtime::isRuntimeFeature(key)) {
      return absl::InvalidArgumentError(
          fmt::format("overload threshold runtime key '{}' is reserved for runtime features", key));
    }
    const auto* runtime_threshold =
        key.empty() ? nullptr
                    : &runtime_thresholds.try_emplace(key, NoRuntimeThreshold).first->second;
    trigger = std::make_unique<ThresholdTriggerImpl>(threshold.value(), runtime_threshold);
    break;
  }
  case envoy::config::overload::v3::Trigger::TriggerOneofCase::kScaled: {
    auto trigger_or_error = ScaledTriggerImpl::create(trigger_config.scaled());
    RETURN_IF_NOT_OK(trigger_or_error.status());
    trigger = std::move(trigger_or_error.value());
    break;
  }
  case envoy::config::overload::v3::Trigger::TriggerOneofCase::TRIGGER_ONEOF_NOT_SET:
    return absl::InvalidArgumentError(
        absl::StrCat("action not set for trigger ", trigger_config.name()));
  }

  return trigger;
}

namespace {

Stats::Counter& makeCounter(Stats::Scope& scope, absl::string_view name_of_stat) {
  Stats::StatNameManagedStorage stat_name(name_of_stat, scope.symbolTable());
  return scope.counterFromStatName(stat_name.statName());
}

Stats::Counter& makeCounter(Stats::Scope& scope, absl::string_view a, absl::string_view b) {
  return makeCounter(scope, absl::StrCat("overload.", a, ".", b));
}

Stats::Gauge& makeGauge(Stats::Scope& scope, absl::string_view a, absl::string_view b,
                        Stats::Gauge::ImportMode import_mode) {
  Stats::StatNameManagedStorage stat_name(absl::StrCat("overload.", a, ".", b),
                                          scope.symbolTable());
  return scope.gaugeFromStatName(stat_name.statName(), import_mode);
}

Stats::Histogram& makeHistogram(Stats::Scope& scope, absl::string_view name,
                                Stats::Histogram::Unit unit) {
  Stats::StatNameManagedStorage stat_name(absl::StrCat("overload.", name), scope.symbolTable());
  return scope.histogramFromStatName(stat_name.statName(), unit);
}

absl::StatusOr<Event::ScaledTimerType> parseTimerType(
    envoy::config::overload::v3::ScaleTimersOverloadActionConfig::TimerType config_timer_type) {
  using Config = envoy::config::overload::v3::ScaleTimersOverloadActionConfig;

  switch (config_timer_type) {
  case Config::HTTP_DOWNSTREAM_CONNECTION_IDLE:
    return Event::ScaledTimerType::HttpDownstreamIdleConnectionTimeout;
  case Config::HTTP_DOWNSTREAM_STREAM_IDLE:
    return Event::ScaledTimerType::HttpDownstreamIdleStreamTimeout;
  case Config::TRANSPORT_SOCKET_CONNECT:
    return Event::ScaledTimerType::TransportSocketConnectTimeout;
  case Config::HTTP_DOWNSTREAM_CONNECTION_MAX:
    return Event::ScaledTimerType::HttpDownstreamMaxConnectionTimeout;
  case Config::HTTP_DOWNSTREAM_STREAM_FLUSH:
    return Event::ScaledTimerType::HttpDownstreamStreamFlush;
  default:
    return absl::InvalidArgumentError(
        fmt::format("Unknown timer type {}", static_cast<int>(config_timer_type)));
  }
}

absl::StatusOr<std::string> resolveFactoryType(const Protobuf::Any& typed_config) {
  std::string factory_type;
  TRY_ASSERT_MAIN_THREAD { factory_type = Envoy::Config::Utility::getFactoryType(typed_config); }
  END_TRY
  CATCH(const EnvoyException& e, { return absl::InvalidArgumentError(e.what()); });
  return factory_type;
}

bool isScaleTimersConfig(absl::string_view factory_type) {
  using Config = envoy::config::overload::v3::ScaleTimersOverloadActionConfig;
  return factory_type == Config::default_instance().GetTypeName();
}

absl::StatusOr<std::optional<std::string>>
validateAndGetReduceTimeoutsConfigType(const envoy::config::overload::v3::OverloadAction& action) {
  const auto& name = action.name();
  const auto& well_known_actions = OverloadActionNames::get().WellKnownActions;
  const bool is_well_known = std::find(well_known_actions.begin(), well_known_actions.end(),
                                       name) != well_known_actions.end();

  std::string factory_type;
  if (action.has_typed_config()) {
    auto factory_type_or_error = resolveFactoryType(action.typed_config());
    if (!factory_type_or_error.ok()) {
      return absl::InvalidArgumentError(
          fmt::format("Overload action \"{}\" has an invalid typed_config: {}", name,
                      factory_type_or_error.status().message()));
    }
    if (factory_type_or_error->empty()) {
      return absl::InvalidArgumentError(fmt::format(
          "Overload action \"{}\" has an invalid typed_config: type_url is empty", name));
    }
    factory_type = std::move(*factory_type_or_error);
  }

  const bool has_scale_timers_config = isScaleTimersConfig(factory_type);
  const bool is_reduce_timeouts = name == OverloadActionNames::get().ReduceTimeouts ||
                                  (!is_well_known && has_scale_timers_config);
  if (is_reduce_timeouts && !action.has_typed_config()) {
    return absl::InvalidArgumentError(
        fmt::format("Overload action \"{}\" requires typed_config", name));
  }
  if (!is_well_known && !is_reduce_timeouts) {
    return absl::InvalidArgumentError(absl::StrCat("Unknown Overload Manager Action ", name));
  }
  if (is_well_known && name != OverloadActionNames::get().ReduceTimeouts &&
      has_scale_timers_config) {
    return absl::InvalidArgumentError(
        fmt::format("Overload action name \"{}\" conflicts with its typed config", name));
  }
  if (!is_well_known && has_scale_timers_config &&
      absl::StartsWith(name, ReservedOverloadActionNamePrefix)) {
    return absl::InvalidArgumentError(
        fmt::format("Overload action name \"{}\" uses reserved prefix \"{}\"", name,
                    ReservedOverloadActionNamePrefix));
  }

  if (is_reduce_timeouts) {
    return std::optional<std::string>{std::move(factory_type)};
  }
  return std::nullopt;
}

absl::StatusOr<Event::ScaledTimerTypeMap>
parseTimerMinimums(const Protobuf::Any& typed_config, absl::string_view factory_type,
                   ProtobufMessage::ValidationVisitor& validation_visitor) {
  using Config = envoy::config::overload::v3::ScaleTimersOverloadActionConfig;
  if (!isScaleTimersConfig(factory_type)) {
    return absl::InvalidArgumentError(fmt::format("typed_config resolves to {} instead of {}",
                                                  factory_type,
                                                  Config::default_instance().GetTypeName()));
  }

  Config action_config;
  TRY_ASSERT_MAIN_THREAD {
    RETURN_IF_NOT_OK(Envoy::Config::Utility::translateOpaqueConfig(typed_config, validation_visitor,
                                                                   action_config));
    MessageUtil::validate(action_config, validation_visitor);
  }
  END_TRY
  CATCH(const EnvoyException& e, { return absl::InvalidArgumentError(e.what()); });

  Event::ScaledTimerTypeMap timer_minimums;

  for (const auto& scale_timer : action_config.timer_scale_factors()) {
    auto timer_or_error = parseTimerType(scale_timer.timer());
    RETURN_IF_NOT_OK(timer_or_error.status());
    const Event::ScaledTimerType timer_type = *timer_or_error;

    const Event::ScaledTimerMinimum minimum =
        scale_timer.has_min_timeout()
            ? Event::ScaledTimerMinimum(Event::AbsoluteMinimum(std::chrono::milliseconds(
                  DurationUtil::durationToMilliseconds(scale_timer.min_timeout()))))
            : Event::ScaledTimerMinimum(
                  Event::ScaledMinimum(UnitFloat(scale_timer.min_scale().value() / 100.0)));

    auto [_, inserted] = timer_minimums.insert(std::make_pair(timer_type, minimum));
    UNREFERENCED_PARAMETER(_);
    if (!inserted) {
      return absl::InvalidArgumentError(fmt::format("Found duplicate entry for timer type {}",
                                                    Config::TimerType_Name(scale_timer.timer())));
    }
  }

  return timer_minimums;
}

// Routes timer types owned by named reduce_timeouts actions to per-action managers; all other
// timers use the main manager.
class MultiActionScaledRangeTimerManager : public Event::ScaledRangeTimerManager {
public:
  explicit MultiActionScaledRangeTimerManager(Event::ScaledRangeTimerManagerPtr main_manager)
      : main_manager_(std::move(main_manager)) {}

  Event::TimerPtr createTimer(Event::ScaledTimerMinimum minimum, Event::TimerCb callback) override {
    return main_manager_->createTimer(minimum, std::move(callback));
  }

  Event::TimerPtr createTimer(Event::ScaledTimerType timer_type, Event::TimerCb callback) override {
    auto it = timer_managers_.find(timer_type);
    if (it == timer_managers_.end()) {
      return main_manager_->createTimer(timer_type, std::move(callback));
    }
    return it->second->createTimer(timer_type, std::move(callback));
  }

  void setScaleFactor(UnitFloat scale_factor) override {
    // Global interface override; action callbacks update only their own manager.
    main_manager_->setScaleFactor(scale_factor);
    for (const auto& action_manager : action_managers_) {
      action_manager->setScaleFactor(scale_factor);
    }
  }

  Event::ScaledRangeTimerManager* addTimerManager(const Event::ScaledTimerTypeMap& timer_minimums,
                                                  Event::ScaledRangeTimerManagerPtr timer_manager) {
    Event::ScaledRangeTimerManager* manager = timer_manager.get();
    // Timer ownership was validated before managers are constructed.
    for (const auto& timer_minimum : timer_minimums) {
      const auto [_, inserted] = timer_managers_.emplace(timer_minimum.first, manager);
      UNREFERENCED_PARAMETER(_);
      ASSERT(inserted);
    }
    action_managers_.push_back(std::move(timer_manager));
    return manager;
  }

private:
  Event::ScaledRangeTimerManagerPtr main_manager_;
  std::vector<Event::ScaledRangeTimerManagerPtr> action_managers_;
  absl::flat_hash_map<Event::ScaledTimerType, Event::ScaledRangeTimerManager*> timer_managers_;
};

} // namespace

/**
 * Thread-local copy of the state of each configured overload action.
 */
class ThreadLocalOverloadStateImpl : public ThreadLocalOverloadState {
public:
  explicit ThreadLocalOverloadStateImpl(
      const Event::Dispatcher& dispatcher,
      const NamedOverloadActionSymbolTable& action_symbol_table,
      std::shared_ptr<absl::node_hash_map<OverloadProactiveResourceName, ProactiveResource>>&
          proactive_resources)
      : dispatcher_(dispatcher), action_symbol_table_(action_symbol_table),
        actions_(action_symbol_table.size(), OverloadActionState(UnitFloat::min())),
        proactive_resources_(proactive_resources) {}

  const OverloadActionState& getState(const std::string& action) override {
    ASSERT(dispatcher_.isThreadSafe());
    if (const auto symbol = action_symbol_table_.lookup(action); symbol != std::nullopt) {
      return actions_[symbol->index()];
    }
    return always_inactive_;
  }

  void setState(NamedOverloadActionSymbolTable::Symbol action, OverloadActionState state) {
    ASSERT(dispatcher_.isThreadSafe());
    actions_[action.index()] = state;
  }

  bool tryAllocateResource(OverloadProactiveResourceName resource_name,
                           int64_t increment) override {
    ASSERT(dispatcher_.isThreadSafe());
    const auto proactive_resource = proactive_resources_->find(resource_name);
    if (proactive_resource == proactive_resources_->end()) {
      ENVOY_LOG_MISC(warn, "Failed to allocate resource usage, resource monitor is not configured");
      return false;
    }

    return proactive_resource->second.tryAllocateResource(increment);
  }

  bool tryDeallocateResource(OverloadProactiveResourceName resource_name,
                             int64_t decrement) override {
    ASSERT(dispatcher_.isThreadSafe());
    const auto proactive_resource = proactive_resources_->find(resource_name);
    if (proactive_resource == proactive_resources_->end()) {
      ENVOY_LOG_MISC(warn,
                     "Failed to deallocate resource usage, resource monitor is not configured");
      return false;
    }

    return proactive_resource->second.tryDeallocateResource(decrement);
  }

  bool isResourceMonitorEnabled(OverloadProactiveResourceName resource_name) override {
    ASSERT(dispatcher_.isThreadSafe());
    const auto proactive_resource = proactive_resources_->find(resource_name);
    return proactive_resource != proactive_resources_->end();
  }

  ProactiveResourceMonitorOptRef
  getProactiveResourceMonitorForTest(OverloadProactiveResourceName resource_name) override {
    ASSERT(dispatcher_.isThreadSafe());
    const auto proactive_resource = proactive_resources_->find(resource_name);
    if (proactive_resource == proactive_resources_->end()) {
      ENVOY_LOG_MISC(warn, "Failed to get resource usage, resource monitor is not configured");
      return makeOptRefFromPtr<ProactiveResourceMonitor>(nullptr);
    }
    return proactive_resource->second.getProactiveResourceMonitorForTest();
  }

private:
  static const OverloadActionState always_inactive_;
  const Event::Dispatcher& dispatcher_;
  const NamedOverloadActionSymbolTable& action_symbol_table_;
  std::vector<OverloadActionState> actions_;
  std::shared_ptr<absl::node_hash_map<OverloadProactiveResourceName, ProactiveResource>>
      proactive_resources_;
};

const OverloadActionState ThreadLocalOverloadStateImpl::always_inactive_{UnitFloat::min()};

NamedOverloadActionSymbolTable::Symbol
NamedOverloadActionSymbolTable::get(absl::string_view string) {
  if (auto it = table_.find(string); it != table_.end()) {
    return Symbol(it->second);
  }

  size_t index = table_.size();

  names_.emplace_back(string);
  table_.emplace(std::make_pair(string, index));

  return Symbol(index);
}

std::optional<NamedOverloadActionSymbolTable::Symbol>
NamedOverloadActionSymbolTable::lookup(absl::string_view string) const {
  if (auto it = table_.find(string); it != table_.end()) {
    return Symbol(it->second);
  }
  return std::nullopt;
}

const absl::string_view NamedOverloadActionSymbolTable::name(Symbol symbol) const {
  return names_.at(symbol.index());
}

absl::StatusOr<std::unique_ptr<OverloadAction>>
OverloadAction::create(const envoy::config::overload::v3::OverloadAction& config,
                       Stats::Scope& stats_scope, RuntimeThresholds& runtime_thresholds) {
  absl::Status creation_status = absl::OkStatus();
  auto ret = std::unique_ptr<OverloadAction>(
      new OverloadAction(config, stats_scope, runtime_thresholds, creation_status));
  RETURN_IF_NOT_OK(creation_status);
  return ret;
}

OverloadAction::OverloadAction(const envoy::config::overload::v3::OverloadAction& config,
                               Stats::Scope& stats_scope, RuntimeThresholds& runtime_thresholds,
                               absl::Status& creation_status)
    : state_(OverloadActionState::inactive()),
      active_gauge_(
          makeGauge(stats_scope, config.name(), "active", Stats::Gauge::ImportMode::NeverImport)),
      scale_percent_gauge_(makeGauge(stats_scope, config.name(), "scale_percent",
                                     Stats::Gauge::ImportMode::NeverImport)) {
  for (const auto& trigger_config : config.triggers()) {
    auto trigger_or_error = createTriggerFromConfig(trigger_config, runtime_thresholds);
    SET_AND_RETURN_IF_NOT_OK(trigger_or_error.status(), creation_status);
    if (!triggers_.try_emplace(trigger_config.name(), std::move(*trigger_or_error)).second) {
      creation_status = absl::InvalidArgumentError(
          absl::StrCat("Duplicate trigger resource for overload action ", config.name()));
      return;
    }
  }

  active_gauge_.set(0);
  scale_percent_gauge_.set(0);
}

bool OverloadAction::updateResourcePressure(const std::string& name, double pressure) {
  const OverloadActionState old_state = getState();

  auto it = triggers_.find(name);
  ASSERT(it != triggers_.end());
  if (!it->second->updateValue(pressure)) {
    return false;
  }
  const auto trigger_new_state = it->second->actionState();
  active_gauge_.set(trigger_new_state.isSaturated() ? 1 : 0);
  scale_percent_gauge_.set(trigger_new_state.value().value() * 100);

  {
    // Compute the new state as the maximum over all trigger states.
    OverloadActionState new_state = OverloadActionState::inactive();
    for (auto& trigger : triggers_) {
      const auto trigger_state = trigger.second->actionState();
      if (trigger_state.value() > new_state.value()) {
        new_state = trigger_state;
      }
    }
    state_ = new_state;
  }

  return state_.value() != old_state.value();
}

OverloadActionState OverloadAction::getState() const { return state_; }

absl::StatusOr<std::unique_ptr<LoadShedPointImpl>> LoadShedPointImpl::create(
    const envoy::config::overload::v3::LoadShedPoint& config, Stats::Scope& stats_scope,
    Random::RandomGenerator& random_generator,
    const SynchronousFeedbackResourceMonitorMap& synchronous_feedback_resources,
    RuntimeThresholds& runtime_thresholds) {
  absl::Status creation_status = absl::OkStatus();
  auto ret = std::unique_ptr<LoadShedPointImpl>(
      new LoadShedPointImpl(config, stats_scope, random_generator, synchronous_feedback_resources,
                            runtime_thresholds, creation_status));
  RETURN_IF_NOT_OK(creation_status);
  return ret;
}
LoadShedPointImpl::LoadShedPointImpl(
    const envoy::config::overload::v3::LoadShedPoint& config, Stats::Scope& stats_scope,
    Random::RandomGenerator& random_generator,
    const SynchronousFeedbackResourceMonitorMap& synchronous_feedback_resources,
    RuntimeThresholds& runtime_thresholds, absl::Status& creation_status)
    : name_(config.name()), scale_percent_(makeGauge(stats_scope, config.name(), "scale_percent",
                                                     Stats::Gauge::ImportMode::NeverImport)),
      shed_load_counter_(makeCounter(stats_scope, config.name(), "shed_load_count")),
      random_generator_(random_generator) {
  absl::flat_hash_set<absl::string_view> seen_triggers;
  for (const auto& trigger_config : config.triggers()) {
    if (!seen_triggers.insert(trigger_config.name()).second) {
      creation_status = absl::InvalidArgumentError(
          absl::StrCat("Duplicate trigger resource for LoadShedPoint ", config.name()));
      return;
    }
    auto trigger_or_error = createTriggerFromConfig(trigger_config, runtime_thresholds);
    SET_AND_RETURN_IF_NOT_OK(trigger_or_error.status(), creation_status);
    if (auto it = synchronous_feedback_resources.find(trigger_config.name());
        it != synchronous_feedback_resources.end()) {
      synchronous_feedback_triggers_.emplace_back(std::move(*trigger_or_error), it->second);
    } else {
      periodic_triggers_.emplace(trigger_config.name(), std::move(*trigger_or_error));
    }
  }
};

void LoadShedPointImpl::updateResource(absl::string_view resource_name,
                                       double resource_utilization) {
  auto it = periodic_triggers_.find(resource_name);
  if (it == periodic_triggers_.end()) {
    return;
  }

  it->second->updateValue(resource_utilization);
  updateProbabilityShedLoad();
}

void LoadShedPointImpl::updateProbabilityShedLoad() {
  float max_periodic = 0.0f;
  for (const auto& [name, trigger] : periodic_triggers_) {
    max_periodic = std::max(max_periodic, trigger->actionState().value().value());
  }
  periodic_shed_probability_.store(max_periodic);

  // Update stats.
  scale_percent_.set(100 * max_periodic);
}

bool LoadShedPointImpl::shouldShedLoad() {
  float probability = periodic_shed_probability_.load(std::memory_order_relaxed);
  for (const auto& trigger : synchronous_feedback_triggers_) {
    probability = std::max(probability, trigger.shedProbability());
  }

  if (random_generator_.bernoulli(UnitFloat(probability))) {
    shed_load_counter_.inc();
    return true;
  }

  for (const auto& trigger : synchronous_feedback_triggers_) {
    trigger.onLoadAccepted(name_);
  }
  return false;
}

absl::StatusOr<std::unique_ptr<OverloadManagerImpl>>
OverloadManagerImpl::create(Event::Dispatcher& dispatcher, Stats::Scope& stats_scope,
                            ThreadLocal::SlotAllocator& slot_allocator,
                            const envoy::config::overload::v3::OverloadManager& config,
                            ProtobufMessage::ValidationVisitor& validation_visitor, Api::Api& api,
                            const Server::Options& options, Runtime::Loader& runtime) {
  absl::Status creation_status = absl::OkStatus();
  auto ret = std::unique_ptr<OverloadManagerImpl>(
      new OverloadManagerImpl(dispatcher, stats_scope, slot_allocator, config, validation_visitor,
                              api, options, runtime, creation_status));
  RETURN_IF_NOT_OK(creation_status);
  return ret;
}
OverloadManagerImpl::OverloadManagerImpl(Event::Dispatcher& dispatcher, Stats::Scope& stats_scope,
                                         ThreadLocal::SlotAllocator& slot_allocator,
                                         const envoy::config::overload::v3::OverloadManager& config,
                                         ProtobufMessage::ValidationVisitor& validation_visitor,
                                         Api::Api& api, const Server::Options& options,
                                         Runtime::Loader& runtime, absl::Status& creation_status)
    : dispatcher_(dispatcher), time_source_(api.timeSource()), runtime_(runtime),
      tls_(slot_allocator), refresh_interval_(std::chrono::milliseconds(
                                PROTOBUF_GET_MS_OR_DEFAULT(config, refresh_interval, 1000))),
      refresh_interval_delays_(makeHistogram(stats_scope, "refresh_interval_delay",
                                             Stats::Histogram::Unit::Milliseconds)),
      proactive_resources_(
          std::make_unique<
              absl::node_hash_map<OverloadProactiveResourceName, ProactiveResource>>()) {
  Configuration::ResourceMonitorFactoryContextImpl context(dispatcher, options, api,
                                                           validation_visitor, runtime);
  SynchronousFeedbackResourceMonitorMap synchronous_feedback_resources;
  // We should hide impl details from users, for them there should be no distinction between
  // proactive and regular resource monitors in configuration API. But internally we will maintain
  // two distinct collections of proactive and regular resources. Proactive resources are not
  // subject to periodic flushes and can be recalculated/updated on demand by invoking
  // `tryAllocateResource/tryDeallocateResource` via thread local overload state.
  for (const auto& resource : config.resource_monitors()) {
    const auto& name = resource.name();
    // Check if it is a proactive resource.
    auto proactive_resource_it =
        OverloadProactiveResources::get().proactive_action_name_to_resource_.find(name);
    ENVOY_LOG(debug, "Evaluating resource {}", name);
    bool result = false;
    if (proactive_resource_it !=
        OverloadProactiveResources::get().proactive_action_name_to_resource_.end()) {
      ENVOY_LOG(debug, "Adding proactive resource monitor for {}", name);
      auto& factory =
          Config::Utility::getAndCheckFactory<Configuration::ProactiveResourceMonitorFactory>(
              resource);
      auto config =
          Config::Utility::translateToFactoryConfig(resource, validation_visitor, factory);
      auto monitor = factory.createProactiveResourceMonitor(*config, context);
      result =
          proactive_resources_
              ->try_emplace(proactive_resource_it->second, name, std::move(monitor), stats_scope)
              .second;
    } else {
      ENVOY_LOG(debug, "Adding resource monitor for {}", name);
      auto& factory =
          Config::Utility::getAndCheckFactory<Configuration::ResourceMonitorFactory>(resource);
      auto config =
          Config::Utility::translateToFactoryConfig(resource, validation_visitor, factory);
      auto monitor_or_error = factory.createResourceMonitor(*config, context);
      if (!monitor_or_error.ok()) {
        creation_status = monitor_or_error.status();
        return;
      }
      ResourceMonitorSharedPtr monitor = std::move(monitor_or_error.value());
      result = resources_.try_emplace(name, name, monitor, *this, stats_scope).second;
      if (result) {
        if (auto sf_monitor =
                std::dynamic_pointer_cast<SynchronousFeedbackResourceMonitor>(monitor);
            sf_monitor != nullptr) {
          synchronous_feedback_resources.emplace(name, std::move(sf_monitor));
        }
      }
    }
    if (!result) {
      creation_status =
          absl::InvalidArgumentError(absl::StrCat("Duplicate resource monitor ", name));
      return;
    }
  }

  absl::flat_hash_map<Event::ScaledTimerType, std::string> timer_actions;

  for (const auto& action : config.actions()) {
    const auto& name = action.name();
    const auto symbol = action_symbol_table_.get(name);
    ENVOY_LOG(debug, "Adding overload action {}", name);

    auto reduce_timeouts_config_type_or_error = validateAndGetReduceTimeoutsConfigType(action);
    SET_AND_RETURN_IF_NOT_OK(reduce_timeouts_config_type_or_error.status(), creation_status);
    const auto& reduce_timeouts_config_type = *reduce_timeouts_config_type_or_error;

    // TODO: use in place construction once https://github.com/abseil/abseil-cpp/issues/388 is
    // addressed
    // We cannot currently use in place construction as the OverloadAction constructor may fail,
    // causing an inconsistent internal state of the actions_ map, which on destruction results in
    // an invalid free.
    auto action_or_error = OverloadAction::create(action, stats_scope, runtime_thresholds_);
    SET_AND_RETURN_IF_NOT_OK(action_or_error.status(), creation_status);
    auto result = actions_.try_emplace(symbol, std::move(*action_or_error));
    if (!result.second) {
      creation_status =
          absl::InvalidArgumentError(absl::StrCat("Duplicate overload action ", name));
      return;
    }

    if (reduce_timeouts_config_type.has_value()) {
      auto timer_or_error = parseTimerMinimums(action.typed_config(), *reduce_timeouts_config_type,
                                               validation_visitor);
      SET_AND_RETURN_IF_NOT_OK(timer_or_error.status(), creation_status);

      for (const auto& timer_minimum : *timer_or_error) {
        const auto [owner, inserted] = timer_actions.try_emplace(timer_minimum.first, name);
        if (!inserted) {
          creation_status = absl::InvalidArgumentError(
              fmt::format("Timer type is configured by both overload actions \"{}\" and \"{}\"",
                          owner->second, name));
          return;
        }
      }

      auto timer_minimums =
          std::make_shared<const Event::ScaledTimerTypeMap>(std::move(*timer_or_error));
      if (name == OverloadActionNames::get().ReduceTimeouts) {
        timer_minimums_ = std::move(timer_minimums);
      } else {
        timer_minimums_by_action_.emplace(name, std::move(timer_minimums));
      }
    } else if (name == OverloadActionNames::get().ResetStreams) {
      if (!config.has_buffer_factory_config()) {
        creation_status = absl::InvalidArgumentError(
            fmt::format("Overload action \"{}\" requires buffer_factory_config.", name));
        return;
      }
      makeCounter(api.rootScope(), OverloadActionStatsNames::get().ResetStreamsCount);
    } else if (name == OverloadActionNames::get().ShrinkHeap) {
      if (action.has_typed_config()) {
        shrink_heap_config_ =
            MessageUtil::anyConvertAndValidate<envoy::config::overload::v3::ShrinkHeapConfig>(
                action.typed_config(), validation_visitor);
      }
    } else if (action.has_typed_config()) {
      creation_status = absl::InvalidArgumentError(fmt::format(
          "Overload action \"{}\" has an unexpected value for the typed_config field", name));
      return;
    }

    for (const auto& trigger : action.triggers()) {
      const std::string& resource = trigger.name();
      auto proactive_resource_it =
          OverloadProactiveResources::get().proactive_action_name_to_resource_.find(resource);

      if (!resources_.contains(resource) &&
          proactive_resource_it ==
              OverloadProactiveResources::get().proactive_action_name_to_resource_.end()) {
        creation_status = absl::InvalidArgumentError(
            fmt::format("Unknown trigger resource {} for overload action {}", resource, name));
        return;
      }
      resource_to_actions_.insert(std::make_pair(resource, symbol));
    }
  }

  // Validate the trigger resources for Load shedPoints.
  for (const auto& point : config.loadshed_points()) {
    const auto action_symbol = action_symbol_table_.lookup(point.name());
    if (action_symbol.has_value() && actions_.contains(*action_symbol)) {
      creation_status = absl::InvalidArgumentError(
          fmt::format("Load shed point \"{}\" conflicts with an overload action of the same name",
                      point.name()));
      return;
    }

    for (const auto& trigger : point.triggers()) {
      if (!resources_.contains(trigger.name())) {
        creation_status = absl::InvalidArgumentError(fmt::format(
            "Unknown trigger resource {} for loadshed point {}", trigger.name(), point.name()));
        return;
      }
    }

    auto load_shed_or_error =
        LoadShedPointImpl::create(point, api.rootScope(), api.randomGenerator(),
                                  synchronous_feedback_resources, runtime_thresholds_);
    SET_AND_RETURN_IF_NOT_OK(load_shed_or_error.status(), creation_status);
    const auto result = loadshed_points_.try_emplace(point.name(), *std::move(load_shed_or_error));

    if (!result.second) {
      creation_status =
          absl::InvalidArgumentError(absl::StrCat("Duplicate loadshed point ", point.name()));
      return;
    }
  }
}

void OverloadManagerImpl::start() {
  ASSERT(!started_);
  started_ = true;

  tls_.set([this](Event::Dispatcher& dispatcher) {
    return std::make_shared<ThreadLocalOverloadStateImpl>(dispatcher, action_symbol_table_,
                                                          proactive_resources_);
  });

  if (!runtime_thresholds_.empty()) {
    refreshRuntimeThresholds();
    runtime_update_handle_ = runtime_.addUpdateCallback([this]() { refreshRuntimeThresholds(); });
  }

  if (resources_.empty()) {
    return;
  }

  timer_ = dispatcher_.createTimer([this]() -> void {
    // Guarantee that all resource updates get flushed after no more than one refresh_interval_.
    flushResourceUpdates();

    // Start a new flush epoch. If all resource updates complete before this callback runs, the last
    // resource update will call flushResourceUpdates to flush the whole batch early.
    ++flush_epoch_;
    flush_awaiting_updates_ = resources_.size() + proactive_resources_->size();

    for (auto& resource : resources_) {
      resource.second.update(flush_epoch_);
    }

    for (auto& resource : *proactive_resources_) {
      const double pressure = resource.second.updateResourcePressure();
      updateResourcePressure(OverloadProactiveResources::get().resourceToName(resource.first),
                             pressure, flush_epoch_);
    }

    // Record delay.
    auto now = time_source_.monotonicTime();
    std::chrono::milliseconds delay =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - time_resources_last_measured_);
    refresh_interval_delays_.recordValue(delay.count());
    time_resources_last_measured_ = now;

    timer_->enableTimer(refresh_interval_);
  });

  time_resources_last_measured_ = time_source_.monotonicTime();
  timer_->enableTimer(refresh_interval_);
}

void OverloadManagerImpl::stop() {
  runtime_update_handle_.reset();

  // Disable any pending timeouts.
  if (timer_) {
    timer_->disableTimer();
  }

  // Clear the resource map to block on any pending updates.
  resources_.clear();

  // TODO(nezdolik): wrap proactive monitors into atomic? and clear it here
}

void OverloadManagerImpl::refreshRuntimeThresholds() {
  const auto& snapshot = runtime_.snapshot();
  for (auto& [key, threshold] : runtime_thresholds_) {
    double value = snapshot.getDouble(key, NoRuntimeThreshold);
    if (!(value >= 0.0 && value <= 1.0)) {
      if (value != NoRuntimeThreshold || snapshot.get(key).has_value()) {
        ENVOY_LOG_EVERY_POW_2(warn,
                              "Invalid overload threshold for runtime key '{}': expected a finite "
                              "double in [0, 1], using the configured threshold",
                              key);
      }
      value = NoRuntimeThreshold;
    }
    if (value != threshold.load(std::memory_order_relaxed)) {
      threshold.store(value, std::memory_order_relaxed);
    }
  }
}

bool OverloadManagerImpl::registerForAction(const std::string& action,
                                            Event::Dispatcher& dispatcher,
                                            OverloadActionCb callback) {
  ASSERT(!started_);
  const auto symbol = action_symbol_table_.get(action);

  if (!actions_.contains(symbol)) {
    ENVOY_LOG(debug, "No overload action is configured for {}.", action);
    return false;
  }

  action_to_callbacks_.emplace(std::piecewise_construct, std::forward_as_tuple(symbol),
                               std::forward_as_tuple(dispatcher, callback));
  return true;
}

ThreadLocalOverloadState& OverloadManagerImpl::getThreadLocalOverloadState() { return *tls_; }
Event::ScaledRangeTimerManagerFactory OverloadManagerImpl::scaledTimerFactory() {
  return [this](Event::Dispatcher& dispatcher) -> Event::ScaledRangeTimerManagerPtr {
    auto main_manager = createScaledRangeTimerManager(dispatcher, timer_minimums_);
    registerForAction(OverloadActionNames::get().ReduceTimeouts, dispatcher,
                      [manager = main_manager.get()](OverloadActionState scale_state) {
                        manager->setScaleFactor(scale_state.value().invert());
                      });

    if (timer_minimums_by_action_.empty()) {
      return main_manager;
    }

    auto multi_action_manager =
        std::make_unique<MultiActionScaledRangeTimerManager>(std::move(main_manager));
    for (const auto& [action_name, timer_minimums] : timer_minimums_by_action_) {
      auto timer_manager = createScaledRangeTimerManager(dispatcher, timer_minimums);
      Event::ScaledRangeTimerManager* timer_manager_ptr =
          multi_action_manager->addTimerManager(*timer_minimums, std::move(timer_manager));
      registerForAction(action_name, dispatcher,
                        [timer_manager_ptr](OverloadActionState scale_state) {
                          timer_manager_ptr->setScaleFactor(scale_state.value().invert());
                        });
    }

    return multi_action_manager;
  };
}

LoadShedPoint* OverloadManagerImpl::getLoadShedPoint(absl::string_view point_name) {
  if (auto it = loadshed_points_.find(point_name); it != loadshed_points_.end()) {
    return it->second.get();
  }
  return nullptr;
}

Event::ScaledRangeTimerManagerPtr OverloadManagerImpl::createScaledRangeTimerManager(
    Event::Dispatcher& dispatcher,
    const Event::ScaledTimerTypeMapConstSharedPtr& timer_minimums) const {
  return std::make_unique<Event::ScaledRangeTimerManagerImpl>(dispatcher, timer_minimums);
}

void OverloadManagerImpl::updateResourcePressure(const std::string& resource, double pressure,
                                                 FlushEpochId flush_epoch) {
  auto [start, end] = resource_to_actions_.equal_range(resource);

  std::for_each(start, end, [&](ResourceToActionMap::value_type& entry) {
    const NamedOverloadActionSymbolTable::Symbol action = entry.second;
    auto action_it = actions_.find(action);
    ASSERT(action_it != actions_.end());
    const OverloadActionState old_state = action_it->second->getState();
    if (action_it->second->updateResourcePressure(resource, pressure)) {
      const auto state = action_it->second->getState();

      if (old_state.isSaturated() != state.isSaturated()) {
        ENVOY_LOG(debug, "Overload action {} became {}", action_symbol_table_.name(action),
                  (state.isSaturated() ? "saturated" : "scaling"));
      }

      // Record the updated value to be sent to workers on the next thread-local-state flush, along
      // with any update callbacks. This might overwrite a previous action state change caused by a
      // pressure update for a different resource that hasn't been flushed yet. That's okay because
      // the state recorded here includes the information from all previous resource updates. So
      // even if resource 1 causes an action to have value A, and a later update to resource 2
      // causes the action to have value B, B would have been the result for whichever order the
      // updates to resources 1 and 2 came in.
      state_updates_to_flush_.insert_or_assign(action, state);
      auto [callbacks_start, callbacks_end] = action_to_callbacks_.equal_range(action);
      std::for_each(callbacks_start, callbacks_end, [&](ActionToCallbackMap::value_type& cb_entry) {
        callbacks_to_flush_.insert_or_assign(&cb_entry.second, state);
      });
    }
  });

  for (auto& loadshed_point : loadshed_points_) {
    loadshed_point.second->updateResource(resource, pressure);
  }

  // Eagerly flush updates if this is the last call to updateResourcePressure expected for the
  // current epoch. This assert is always valid because flush_awaiting_updates_ is initialized
  // before each batch of updates, and even if a resource monitor performs a double update, or a
  // previous update callback is late, the logic in OverloadManager::Resource::update() will prevent
  // unexpected calls to this function.
  ASSERT(flush_awaiting_updates_ > 0);
  --flush_awaiting_updates_;
  if (flush_epoch == flush_epoch_ && flush_awaiting_updates_ == 0) {
    flushResourceUpdates();
  }
}

void OverloadManagerImpl::flushResourceUpdates() {
  if (!state_updates_to_flush_.empty()) {
    auto shared_updates = std::make_shared<
        absl::flat_hash_map<NamedOverloadActionSymbolTable::Symbol, OverloadActionState>>();
    std::swap(*shared_updates, state_updates_to_flush_);

    tls_.runOnAllThreads(
        [updates = std::move(shared_updates)](OptRef<ThreadLocalOverloadStateImpl> overload_state) {
          for (const auto& [action, state] : *updates) {
            overload_state->setState(action, state);
          }
        });
  }

  for (const auto& [cb, state] : callbacks_to_flush_) {
    cb->dispatcher_.post([cb = cb, state = state]() { cb->callback_(state); });
  }
  callbacks_to_flush_.clear();
}

OverloadManagerImpl::Resource::Resource(const std::string& name, ResourceMonitorSharedPtr monitor,
                                        OverloadManagerImpl& manager, Stats::Scope& stats_scope)
    : name_(name), monitor_(std::move(monitor)), manager_(manager),
      pressure_gauge_(
          makeGauge(stats_scope, name, "pressure", Stats::Gauge::ImportMode::NeverImport)),
      failed_updates_counter_(makeCounter(stats_scope, name, "failed_updates")),
      skipped_updates_counter_(makeCounter(stats_scope, name, "skipped_updates")) {}

void OverloadManagerImpl::Resource::update(FlushEpochId flush_epoch) {
  if (!pending_update_) {
    pending_update_ = true;
    flush_epoch_ = flush_epoch;
    monitor_->updateResourceUsage(*this);
    return;
  }
  ENVOY_LOG(debug, "Skipping update for resource {} which has pending update", name_);
  skipped_updates_counter_.inc();
}

void OverloadManagerImpl::Resource::onSuccess(const ResourceUsage& usage) {
  pending_update_ = false;
  manager_.updateResourcePressure(name_, usage.resource_pressure_, flush_epoch_);
  pressure_gauge_.set(usage.resource_pressure_ * 100); // convert to percent
}

void OverloadManagerImpl::Resource::onFailure(const absl::Status& error) {
  pending_update_ = false;
  ENVOY_LOG(info, "Failed to update resource {}: {}", name_, error.message());
  failed_updates_counter_.inc();
}

} // namespace Server
} // namespace Envoy
