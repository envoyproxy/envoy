#include "source/common/upstream/outlier_detection_impl.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/cluster/v3/outlier_detection.pb.h"
#include "envoy/data/cluster/v3/outlier_detection_event.pb.h"
#include "envoy/event/dispatcher.h"
#include "envoy/stats/scope.h"

#include "source/common/common/assert.h"
#include "source/common/common/enum_to_int.h"
#include "source/common/common/fmt.h"
#include "source/common/common/utility.h"
#include "source/common/http/codes.h"
#include "source/common/protobuf/utility.h"

namespace Envoy {
namespace Upstream {
namespace Outlier {

absl::StatusOr<DetectorSharedPtr> DetectorImplFactory::createForCluster(
    Cluster& cluster, const envoy::config::cluster::v3::Cluster& cluster_config,
    Event::Dispatcher& dispatcher, Runtime::Loader& runtime, EventLoggerSharedPtr event_logger,
    Random::RandomGenerator& random) {
  if (cluster_config.has_outlier_detection()) {

    return DetectorImpl::create(cluster, cluster_config.outlier_detection(), dispatcher, runtime,
                                dispatcher.timeSource(), std::move(event_logger), random);
  } else {
    return nullptr;
  }
}

DetectorHostMonitorImpl::DetectorHostMonitorImpl(std::shared_ptr<DetectorImpl> detector,
                                                 HostSharedPtr host)
    : detector_(detector), host_(host),
      // add Success Rate monitors
      external_origin_sr_monitor_(envoy::data::cluster::v3::SUCCESS_RATE),
      local_origin_sr_monitor_(envoy::data::cluster::v3::SUCCESS_RATE_LOCAL_ORIGIN) {
  // Setup method to call when putResult is invoked. Depending on the config's
  // split_external_local_origin_errors_ boolean value different method is called.
  put_result_func_ = detector->config().splitExternalLocalOriginErrors()
                         ? &DetectorHostMonitorImpl::putResultWithLocalExternalSplit
                         : &DetectorHostMonitorImpl::putResultNoLocalExternalSplit;
}

void DetectorHostMonitorImpl::eject(MonotonicTime ejection_time) {
  ASSERT(!host_.lock()->healthFlagGet(Host::HealthFlag::FAILED_OUTLIER_CHECK));
  host_.lock()->healthFlagSet(Host::HealthFlag::FAILED_OUTLIER_CHECK);
  num_ejections_++;
  last_ejection_time_ = ejection_time;
}

void DetectorHostMonitorImpl::uneject(MonotonicTime unejection_time) {
  last_unejection_time_ = (unejection_time);
}

void DetectorHostMonitorImpl::degrade(MonotonicTime degraded_time) {
  ASSERT(!host_.lock()->healthFlagGet(Host::HealthFlag::DEGRADED_OUTLIER_DETECTION));
  host_.lock()->healthFlagSet(Host::HealthFlag::DEGRADED_OUTLIER_DETECTION);
  num_degradations_++;
  last_degraded_time_ = degraded_time;
}

void DetectorHostMonitorImpl::undegrade(MonotonicTime undegraded_time) {
  last_undegraded_time_ = undegraded_time;
}

void DetectorHostMonitorImpl::updateCurrentSuccessRateBucket() {
  external_origin_sr_monitor_.updateCurrentSuccessRateBucket();
  local_origin_sr_monitor_.updateCurrentSuccessRateBucket();
}

void DetectorHostMonitorImpl::putHttpResponseCode(uint64_t response_code) {
  external_origin_sr_monitor_.incTotalReqCounter();
  if (Http::CodeUtility::is5xx(response_code)) {
    std::shared_ptr<DetectorImpl> detector = detector_.lock();
    if (!detector) {
      // It's possible for the cluster/detector to go away while we still have a host in use.
      return;
    }
    if (Http::CodeUtility::isGatewayError(response_code)) {
      if (++consecutive_gateway_failure_ ==
          detector->runtime().snapshot().getInteger(
              ConsecutiveGatewayFailureRuntime, detector->config().consecutiveGatewayFailure())) {
        detector->onConsecutiveGatewayFailure(host_.lock());
      }
    } else {
      consecutive_gateway_failure_ = 0;
    }

    if (++consecutive_5xx_ == detector->runtime().snapshot().getInteger(
                                  Consecutive5xxRuntime, detector->config().consecutive5xx())) {
      detector->onConsecutive5xx(host_.lock());
    }
  } else {
    external_origin_sr_monitor_.incSuccessReqCounter();
    consecutive_5xx_ = 0;
    consecutive_gateway_failure_ = 0;
  }
}

std::optional<Http::Code> DetectorHostMonitorImpl::resultToHttpCode(Result result) {
  Http::Code http_code = Http::Code::InternalServerError;

  switch (result) {
  case Result::ExtOriginRequestSuccess:
  case Result::LocalOriginConnectSuccessFinal:
    http_code = Http::Code::OK;
    break;
  case Result::LocalOriginTimeout:
  case Result::LocalOriginRequestTimeout:
    http_code = Http::Code::GatewayTimeout;
    break;
  case Result::LocalOriginConnectFailed:
    http_code = Http::Code::ServiceUnavailable;
    break;
  case Result::ExtOriginRequestFailed:
    http_code = Http::Code::InternalServerError;
    break;
  case Result::ExtOriginRequestDegraded:
    http_code = Http::Code::OK;
    break;
    // LOCAL_ORIGIN_CONNECT_SUCCESS  is used is 2-layer protocols, like HTTP.
    // First connection is established and then higher level protocol runs.
    // If error happens in higher layer protocol, it will be mapped to
    // HTTP code indicating error. In order not to intervene with result of
    // higher layer protocol, this code is not mapped to HTTP code.
  case Result::LocalOriginConnectSuccess:
  // LocalOriginRequestComplete only resets local origin failure counters in split mode.
  case Result::LocalOriginRequestComplete:
    return std::nullopt;
  }

  return {http_code};
}

// Method is called by putResult when external and local origin errors
// are not treated differently. All errors are mapped to HTTP codes.
// Depending on the value of the parameter *code* the function behaves differently:
// - if the *code* is not defined, mapping uses resultToHttpCode method to do mapping.
// - if *code* is defined, it is taken as HTTP code and reported as such to outlier detector.
void DetectorHostMonitorImpl::putResultNoLocalExternalSplit(Result result,
                                                            std::optional<uint64_t> code) {
  // Mark host as degraded if needed, then process normally
  if (result == Result::ExtOriginRequestDegraded) {
    std::shared_ptr<DetectorImpl> detector = detector_.lock();
    if (detector) {
      detector->setHostDegraded(host_.lock());
    }
  }

  if (code) {
    putHttpResponseCode(code.value());
  } else {
    std::optional<Http::Code> http_code = resultToHttpCode(result);
    if (http_code) {
      putHttpResponseCode(enumToInt(http_code.value()));
    }
  }
}

// Method is called by putResult when external and local origin errors
// are treated separately. Local origin errors have separate counters and
// separate success rate monitor.
void DetectorHostMonitorImpl::putResultWithLocalExternalSplit(Result result,
                                                              std::optional<uint64_t> code) {
  switch (result) {
  // SUCCESS is used to report success for connection level. Server may still respond with
  // error, but connection to server was OK.
  case Result::LocalOriginConnectSuccess:
  case Result::LocalOriginConnectSuccessFinal:
    return localOriginNoFailure();
  // Connectivity related errors.
  case Result::LocalOriginTimeout:
  case Result::LocalOriginConnectFailed:
    return localOriginFailure();
  // The upstream accepted the request but did not respond in time. Tracked separately from
  // connection level failures, because the connection that carried the request was fine.
  case Result::LocalOriginRequestTimeout:
    return localOriginRequestFailure();
  // The upstream response finished, so both connection and request level failures are over. The
  // response itself is reported separately as an ExtOrigin* result, which feeds the external
  // origin success rate.
  case Result::LocalOriginRequestComplete:
    resetConsecutiveLocalOriginFailure();
    resetConsecutiveLocalOriginRequestFailure();
    return;
  // EXT_ORIGIN_REQUEST_FAILED is used when connection to server was successful, but transaction on
  // server level failed. Since it it similar to HTTP 5xx, map it to 5xx if HTTP code is not
  // provided.
  case Result::ExtOriginRequestFailed:
    // map it to http code and call http handler.
    putHttpResponseCode(code.value_or(enumToInt(Http::Code::ServiceUnavailable)));
    break;
  // EXT_ORIGIN_REQUEST_SUCCESS is used to report that transaction with upstream server was
  // completed successfully. This means that connection and server level transactions were
  // successful. Map it to http code 200 OK if HTTP code is not provided.
  case Result::ExtOriginRequestSuccess:
    putHttpResponseCode(code.value_or(enumToInt(Http::Code::OK)));
    break;
  case Result::ExtOriginRequestDegraded:
    // Mark host as degraded, then process as successful response
    std::shared_ptr<DetectorImpl> detector = detector_.lock();
    if (detector) {
      detector->setHostDegraded(host_.lock());
    }
    putHttpResponseCode(code.value_or(enumToInt(Http::Code::OK)));
    break;
  }
}

// Method is used by other components to reports success or error.
// It calls putResultWithLocalExternalSplit or put putResultNoLocalExternalSplit via
// std::function. The setting happens in constructor based on split_external_local_origin_errors
// config parameter.
void DetectorHostMonitorImpl::putResult(Result result, std::optional<uint64_t> code) {
  put_result_func_(this, result, code);
}

void DetectorHostMonitorImpl::localOriginFailure() {
  std::shared_ptr<DetectorImpl> detector = detector_.lock();
  if (!detector) {
    // It's possible for the cluster/detector to go away while we still have a host in use.
    return;
  }
  local_origin_sr_monitor_.incTotalReqCounter();
  if (++consecutive_local_origin_failure_ ==
      detector->runtime().snapshot().getInteger(
          ConsecutiveLocalOriginFailureRuntime,
          detector->config().consecutiveLocalOriginFailure())) {
    detector->onConsecutiveLocalOriginFailure(host_.lock());
  }
}

void DetectorHostMonitorImpl::localOriginRequestFailure() {
  std::shared_ptr<DetectorImpl> detector = detector_.lock();
  if (!detector) {
    // It's possible for the cluster/detector to go away while we still have a host in use.
    return;
  }
  local_origin_sr_monitor_.incTotalReqCounter();
  if (++consecutive_local_origin_request_failure_ ==
      detector->runtime().snapshot().getInteger(
          ConsecutiveLocalOriginFailureRuntime,
          detector->config().consecutiveLocalOriginFailure())) {
    detector->onConsecutiveLocalOriginFailure(host_.lock());
  }
}

void DetectorHostMonitorImpl::localOriginNoFailure() {
  std::shared_ptr<DetectorImpl> detector = detector_.lock();
  if (!detector) {
    // It's possible for the cluster/detector to go away while we still have a host in use.
    return;
  }

  local_origin_sr_monitor_.incTotalReqCounter();
  local_origin_sr_monitor_.incSuccessReqCounter();

  resetConsecutiveLocalOriginFailure();
}

DetectorConfig::DetectorConfig(const envoy::config::cluster::v3::OutlierDetection& config)
    : interval_ms_(
          static_cast<uint64_t>(PROTOBUF_GET_MS_OR_DEFAULT(config, interval, DEFAULT_INTERVAL_MS))),
      base_ejection_time_ms_(static_cast<uint64_t>(
          PROTOBUF_GET_MS_OR_DEFAULT(config, base_ejection_time, DEFAULT_BASE_EJECTION_TIME_MS))),
      consecutive_5xx_(static_cast<uint64_t>(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, consecutive_5xx, DEFAULT_CONSECUTIVE_5XX))),
      consecutive_gateway_failure_(static_cast<uint64_t>(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          config, consecutive_gateway_failure, DEFAULT_CONSECUTIVE_GATEWAY_FAILURE))),
      max_ejection_percent_(static_cast<uint64_t>(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          config, max_ejection_percent, DEFAULT_MAX_EJECTION_PERCENT))),
      always_eject_one_host_(
          static_cast<bool>(PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, always_eject_one_host, false))),
      success_rate_minimum_hosts_(static_cast<uint64_t>(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          config, success_rate_minimum_hosts, DEFAULT_SUCCESS_RATE_MINIMUM_HOSTS))),
      success_rate_request_volume_(static_cast<uint64_t>(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          config, success_rate_request_volume, DEFAULT_SUCCESS_RATE_REQUEST_VOLUME))),
      success_rate_stdev_factor_(static_cast<uint64_t>(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          config, success_rate_stdev_factor, DEFAULT_SUCCESS_RATE_STDEV_FACTOR))),
      failure_percentage_threshold_(static_cast<uint64_t>(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          config, failure_percentage_threshold, DEFAULT_FAILURE_PERCENTAGE_THRESHOLD))),
      failure_percentage_minimum_hosts_(static_cast<uint64_t>(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          config, failure_percentage_minimum_hosts, DEFAULT_FAILURE_PERCENTAGE_MINIMUM_HOSTS))),
      failure_percentage_request_volume_(static_cast<uint64_t>(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          config, failure_percentage_request_volume, DEFAULT_FAILURE_PERCENTAGE_REQUEST_VOLUME))),
      enforcing_consecutive_5xx_(static_cast<uint64_t>(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          config, enforcing_consecutive_5xx, DEFAULT_ENFORCING_CONSECUTIVE_5XX))),
      enforcing_consecutive_gateway_failure_(static_cast<uint64_t>(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, enforcing_consecutive_gateway_failure,
                                          DEFAULT_ENFORCING_CONSECUTIVE_GATEWAY_FAILURE))),
      enforcing_success_rate_(static_cast<uint64_t>(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          config, enforcing_success_rate, DEFAULT_ENFORCING_SUCCESS_RATE))),
      enforcing_failure_percentage_(static_cast<uint64_t>(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          config, enforcing_failure_percentage, DEFAULT_ENFORCING_FAILURE_PERCENTAGE))),
      enforcing_failure_percentage_local_origin_(static_cast<uint64_t>(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, enforcing_failure_percentage_local_origin,
                                          DEFAULT_ENFORCING_FAILURE_PERCENTAGE_LOCAL_ORIGIN))),
      split_external_local_origin_errors_(config.split_external_local_origin_errors()),
      consecutive_local_origin_failure_(static_cast<uint64_t>(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          config, consecutive_local_origin_failure, DEFAULT_CONSECUTIVE_LOCAL_ORIGIN_FAILURE))),
      enforcing_consecutive_local_origin_failure_(static_cast<uint64_t>(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, enforcing_consecutive_local_origin_failure,
                                          DEFAULT_ENFORCING_CONSECUTIVE_LOCAL_ORIGIN_FAILURE))),
      enforcing_local_origin_success_rate_(static_cast<uint64_t>(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, enforcing_local_origin_success_rate,
                                          DEFAULT_ENFORCING_LOCAL_ORIGIN_SUCCESS_RATE))),
      // If max_ejection_time was not specified in the config, apply the default or
      // base_ejection_time whatever is larger.
      max_ejection_time_ms_(static_cast<uint64_t>(PROTOBUF_GET_MS_OR_DEFAULT(
          config, max_ejection_time,
          std::max(DEFAULT_MAX_EJECTION_TIME_MS, base_ejection_time_ms_)))),
      max_ejection_time_jitter_ms_(static_cast<uint64_t>(PROTOBUF_GET_MS_OR_DEFAULT(
          config, max_ejection_time_jitter, DEFAULT_MAX_EJECTION_TIME_JITTER_MS))),
      successful_active_health_check_uneject_host_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          config, successful_active_health_check_uneject_host, true)),
      detect_degraded_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, detect_degraded_hosts, false)) {}

DetectorImpl::DetectorImpl(const Cluster& cluster,
                           const envoy::config::cluster::v3::OutlierDetection& config,
                           Event::Dispatcher& dispatcher, Runtime::Loader& runtime,
                           TimeSource& time_source, EventLoggerSharedPtr event_logger,
                           Random::RandomGenerator& random)
    : config_(config), dispatcher_(dispatcher), runtime_(runtime), time_source_(time_source),
      stats_(generateStats(cluster.info()->statsScope())),
      interval_timer_(dispatcher.createTimer([this]() -> void { onIntervalTimer(); })),
      event_logger_(event_logger), random_generator_(random) {
  // Insert success rate initial numbers for each type of SR detector
  external_origin_sr_num_ = {-1, -1};
  local_origin_sr_num_ = {-1, -1};
}

DetectorImpl::~DetectorImpl() {
  for (const auto& host : host_monitors_) {
    if (host.first->healthFlagGet(Host::HealthFlag::FAILED_OUTLIER_CHECK)) {
      ASSERT(ejections_active_helper_.value() > 0);
      ejections_active_helper_.dec();
    }
  }
}

absl::StatusOr<std::shared_ptr<DetectorImpl>>
DetectorImpl::create(Cluster& cluster, const envoy::config::cluster::v3::OutlierDetection& config,
                     Event::Dispatcher& dispatcher, Runtime::Loader& runtime,
                     TimeSource& time_source, EventLoggerSharedPtr event_logger,
                     Random::RandomGenerator& random) {
  std::shared_ptr<DetectorImpl> detector(
      new DetectorImpl(cluster, config, dispatcher, runtime, time_source, event_logger, random));

  if (detector->config().maxEjectionTimeMs() < detector->config().baseEjectionTimeMs()) {
    return absl::InvalidArgumentError(
        "outlier detector's max_ejection_time cannot be smaller than base_ejection_time");
  }
  detector->initialize(cluster);

  return detector;
}

void DetectorImpl::initialize(Cluster& cluster) {
  for (auto& host_set : cluster.prioritySet().hostSetsPerPriority()) {
    for (const HostSharedPtr& host : host_set->hosts()) {
      addHostMonitor(host);
    }
  }

  if (config_.successfulActiveHealthCheckUnejectHost() && cluster.healthChecker() != nullptr) {
    cluster.healthChecker()->addHostCheckCompleteCb(
        [this](HostSharedPtr host, HealthTransition, HealthState current_check_result) {
          // If the host is ejected by outlier detection and active health check succeeds,
          // we should treat this host as healthy.
          if (current_check_result == HealthState::Healthy &&
              !host->healthFlagGet(Host::HealthFlag::FAILED_ACTIVE_HC) &&
              host->healthFlagGet(Host::HealthFlag::FAILED_OUTLIER_CHECK)) {
            host->healthFlagClear(Host::HealthFlag::FAILED_OUTLIER_CHECK);
            unejectHost(host);
          }
        });
  }
  member_update_cb_ = cluster.prioritySet().addMemberUpdateCb(
      [this](const HostVector& hosts_added, const HostVector& hosts_removed) {
        for (const HostSharedPtr& host : hosts_added) {
          addHostMonitor(host);
        }

        for (const HostSharedPtr& host : hosts_removed) {
          ASSERT(host_monitors_.count(host) == 1);
          if (host->healthFlagGet(Host::HealthFlag::FAILED_OUTLIER_CHECK)) {
            ASSERT(ejections_active_helper_.value() > 0);
            ejections_active_helper_.dec();
          }

          host_monitors_.erase(host);
        }
      });

  armIntervalTimer();
}

void DetectorImpl::addHostMonitor(HostSharedPtr host) {
  ASSERT(!host_monitors_.contains(host));
  DetectorHostMonitorImpl* monitor = new DetectorHostMonitorImpl(shared_from_this(), host);
  host_monitors_[host] = monitor;
  host->setOutlierDetector(DetectorHostMonitorPtr{monitor});
}

void DetectorImpl::armIntervalTimer() {
  interval_timer_->enableTimer(std::chrono::milliseconds(
      runtime_.snapshot().getInteger(IntervalMsRuntime, config_.intervalMs())));
}

void DetectorImpl::checkHostForUneject(HostSharedPtr host, DetectorHostMonitorImpl* monitor,
                                       MonotonicTime now) {
  if (!host->healthFlagGet(Host::HealthFlag::FAILED_OUTLIER_CHECK)) {
    return;
  }

  const std::chrono::milliseconds base_eject_time = std::chrono::milliseconds(
      runtime_.snapshot().getInteger(BaseEjectionTimeMsRuntime, config_.baseEjectionTimeMs()));
  const std::chrono::milliseconds max_eject_time = std::chrono::milliseconds(
      runtime_.snapshot().getInteger(MaxEjectionTimeMsRuntime, config_.maxEjectionTimeMs()));
  const std::chrono::milliseconds jitter = monitor->getJitter();
  ASSERT(monitor->numEjections() > 0);
  if ((min(base_eject_time * monitor->ejectTimeBackoff(), max_eject_time) + jitter) <=
      (now - monitor->lastEjectionTime().value())) {
    unejectHost(host);
  }
}

void DetectorImpl::checkHostForUndegrade(HostSharedPtr host, DetectorHostMonitorImpl* monitor,
                                         MonotonicTime now) {
  if (!config_.detectDegraded() ||
      !host->healthFlagGet(Host::HealthFlag::DEGRADED_OUTLIER_DETECTION)) {
    return;
  }

  const std::chrono::milliseconds base_eject_time = std::chrono::milliseconds(
      runtime_.snapshot().getInteger(BaseEjectionTimeMsRuntime, config_.baseEjectionTimeMs()));
  const std::chrono::milliseconds max_eject_time = std::chrono::milliseconds(
      runtime_.snapshot().getInteger(MaxEjectionTimeMsRuntime, config_.maxEjectionTimeMs()));
  const std::chrono::milliseconds jitter = monitor->getJitter();
  ASSERT(monitor->numDegradations() > 0);
  if ((std::min(base_eject_time * monitor->degradeTimeBackoff(), max_eject_time) + jitter) <=
      (now - monitor->lastDegradedTime().value())) {
    host->healthFlagClear(Host::HealthFlag::DEGRADED_OUTLIER_DETECTION);
    monitor->undegrade(time_source_.monotonicTime());
    runCallbacks(host);

    if (event_logger_) {
      event_logger_->logUneject(host);
    }
  }
}

void DetectorImpl::unejectHost(HostSharedPtr host) {
  ejections_active_helper_.dec();
  host->healthFlagClear(Host::HealthFlag::FAILED_OUTLIER_CHECK);
  // Reset the consecutive failure counters to avoid re-ejection on very few new errors due
  // to the non-triggering counter being close to its trigger value.
  host_monitors_[host]->resetConsecutive5xx();
  host_monitors_[host]->resetConsecutiveGatewayFailure();
  host_monitors_[host]->resetConsecutiveLocalOriginFailure();
  host_monitors_[host]->resetConsecutiveLocalOriginRequestFailure();
  host_monitors_[host]->uneject(time_source_.monotonicTime());
  runCallbacks(host);

  if (event_logger_) {
    event_logger_->logUneject(host);
  }
}

bool DetectorImpl::enforceEjection(envoy::data::cluster::v3::OutlierEjectionType type) {
  switch (type) {
    PANIC_ON_PROTO_ENUM_SENTINEL_VALUES;
  case envoy::data::cluster::v3::CONSECUTIVE_5XX:
    return runtime_.snapshot().featureEnabled(EnforcingConsecutive5xxRuntime,
                                              config_.enforcingConsecutive5xx());
  case envoy::data::cluster::v3::CONSECUTIVE_GATEWAY_FAILURE:
    return runtime_.snapshot().featureEnabled(EnforcingConsecutiveGatewayFailureRuntime,
                                              config_.enforcingConsecutiveGatewayFailure());
  case envoy::data::cluster::v3::SUCCESS_RATE:
    return runtime_.snapshot().featureEnabled(EnforcingSuccessRateRuntime,
                                              config_.enforcingSuccessRate());
  case envoy::data::cluster::v3::CONSECUTIVE_LOCAL_ORIGIN_FAILURE:
    return runtime_.snapshot().featureEnabled(EnforcingConsecutiveLocalOriginFailureRuntime,
                                              config_.enforcingConsecutiveLocalOriginFailure());
  case envoy::data::cluster::v3::SUCCESS_RATE_LOCAL_ORIGIN:
    return runtime_.snapshot().featureEnabled(EnforcingLocalOriginSuccessRateRuntime,
                                              config_.enforcingLocalOriginSuccessRate());
  case envoy::data::cluster::v3::FAILURE_PERCENTAGE:
    return runtime_.snapshot().featureEnabled(EnforcingFailurePercentageRuntime,
                                              config_.enforcingFailurePercentage());
  case envoy::data::cluster::v3::FAILURE_PERCENTAGE_LOCAL_ORIGIN:
    return runtime_.snapshot().featureEnabled(EnforcingFailurePercentageLocalOriginRuntime,
                                              config_.enforcingFailurePercentageLocalOrigin());
  case envoy::data::cluster::v3::DEGRADED:
    // Degradation uses its own code path, not the ejection helpers
    IS_ENVOY_BUG("enforceEjection() should not be called for DEGRADED type");
  }

  PANIC_DUE_TO_CORRUPT_ENUM;
}

void DetectorImpl::updateEnforcedEjectionStats(envoy::data::cluster::v3::OutlierEjectionType type) {
  stats_.ejections_enforced_total_.inc();
  switch (type) {
    PANIC_ON_PROTO_ENUM_SENTINEL_VALUES;
  case envoy::data::cluster::v3::SUCCESS_RATE:
    stats_.ejections_enforced_success_rate_.inc();
    break;
  case envoy::data::cluster::v3::CONSECUTIVE_5XX:
    stats_.ejections_enforced_consecutive_5xx_.inc();
    break;
  case envoy::data::cluster::v3::CONSECUTIVE_GATEWAY_FAILURE:
    stats_.ejections_enforced_consecutive_gateway_failure_.inc();
    break;
  case envoy::data::cluster::v3::CONSECUTIVE_LOCAL_ORIGIN_FAILURE:
    stats_.ejections_enforced_consecutive_local_origin_failure_.inc();
    break;
  case envoy::data::cluster::v3::SUCCESS_RATE_LOCAL_ORIGIN:
    stats_.ejections_enforced_local_origin_success_rate_.inc();
    break;
  case envoy::data::cluster::v3::FAILURE_PERCENTAGE:
    stats_.ejections_enforced_failure_percentage_.inc();
    break;
  case envoy::data::cluster::v3::FAILURE_PERCENTAGE_LOCAL_ORIGIN:
    stats_.ejections_enforced_local_origin_failure_percentage_.inc();
    break;
  case envoy::data::cluster::v3::DEGRADED:
    // Degradation uses its own code path, not the ejection helpers
    IS_ENVOY_BUG("updateEnforcedEjectionStats() should not be called for DEGRADED type");
    return;
  }
}

void DetectorImpl::updateDetectedEjectionStats(envoy::data::cluster::v3::OutlierEjectionType type) {
  switch (type) {
    PANIC_ON_PROTO_ENUM_SENTINEL_VALUES;
  case envoy::data::cluster::v3::SUCCESS_RATE:
    stats_.ejections_detected_success_rate_.inc();
    break;
  case envoy::data::cluster::v3::CONSECUTIVE_5XX:
    stats_.ejections_detected_consecutive_5xx_.inc();
    break;
  case envoy::data::cluster::v3::CONSECUTIVE_GATEWAY_FAILURE:
    stats_.ejections_detected_consecutive_gateway_failure_.inc();
    break;
  case envoy::data::cluster::v3::CONSECUTIVE_LOCAL_ORIGIN_FAILURE:
    stats_.ejections_detected_consecutive_local_origin_failure_.inc();
    break;
  case envoy::data::cluster::v3::SUCCESS_RATE_LOCAL_ORIGIN:
    stats_.ejections_detected_local_origin_success_rate_.inc();
    break;
  case envoy::data::cluster::v3::FAILURE_PERCENTAGE:
    stats_.ejections_detected_failure_percentage_.inc();
    break;
  case envoy::data::cluster::v3::FAILURE_PERCENTAGE_LOCAL_ORIGIN:
    stats_.ejections_detected_local_origin_failure_percentage_.inc();
    break;
  case envoy::data::cluster::v3::DEGRADED:
    stats_.ejections_detected_degradation_.inc();
    break;
  }
}

void DetectorImpl::ejectHost(HostSharedPtr host,
                             envoy::data::cluster::v3::OutlierEjectionType type) {
  uint64_t max_ejection_percent = std::min<uint64_t>(
      100, runtime_.snapshot().getInteger(MaxEjectionPercentRuntime, config_.maxEjectionPercent()));
  double ejected_percent = 100.0 * (ejections_active_helper_.value() + 1) / host_monitors_.size();
  // Note this is not currently checked per-priority level, so it is possible
  // for outlier detection to eject all hosts at any given priority level.
  bool should_eject = (ejected_percent <= max_ejection_percent);
  if (config_.alwaysEjectOneHost()) {
    should_eject = (ejections_active_helper_.value() == 0) || should_eject;
  }
  if (should_eject) {
    if (type == envoy::data::cluster::v3::CONSECUTIVE_5XX ||
        type == envoy::data::cluster::v3::SUCCESS_RATE) {
      // Deprecated counter, preserving old behaviour until it's removed.
      stats_.ejections_total_.inc();
    }
    if (enforceEjection(type)) {
      ejections_active_helper_.inc();
      updateEnforcedEjectionStats(type);
      host_monitors_[host]->eject(time_source_.monotonicTime());
      const std::chrono::milliseconds base_eject_time = std::chrono::milliseconds(
          runtime_.snapshot().getInteger(BaseEjectionTimeMsRuntime, config_.baseEjectionTimeMs()));
      const std::chrono::milliseconds max_eject_time = std::chrono::milliseconds(
          runtime_.snapshot().getInteger(MaxEjectionTimeMsRuntime, config_.maxEjectionTimeMs()));

      // Generate random jitter so that not all hosts uneject at the same time,
      // which could possibly generate a connection storm.

      // Retrieve max_eject_time_jitter configuration and then calculate the jitter.
      const uint64_t max_eject_time_jitter = runtime_.snapshot().getInteger(
          MaxEjectionTimeJitterMsRuntime, config_.maxEjectionTimeJitterMs());

      const std::chrono::milliseconds jitter =
          std::chrono::milliseconds(random_generator_() % (max_eject_time_jitter + 1));

      // Save the jitter on the current host_monitor.
      host_monitors_[host]->setJitter(jitter);

      if ((host_monitors_[host]->ejectTimeBackoff() * base_eject_time) <
          (max_eject_time + base_eject_time)) {
        host_monitors_[host]->ejectTimeBackoff()++;
      }

      runCallbacks(host);
      if (event_logger_) {
        event_logger_->logEject(host, *this, type, true);
      }
    } else {
      if (event_logger_) {
        event_logger_->logEject(host, *this, type, false);
      }
    }
  } else {
    stats_.ejections_overflow_.inc();
  }
}

DetectionStats DetectorImpl::generateStats(Stats::Scope& scope) {
  std::string prefix("outlier_detection.");
  return {ALL_OUTLIER_DETECTION_STATS(POOL_COUNTER_PREFIX(scope, prefix),
                                      POOL_GAUGE_PREFIX(scope, prefix))};
}

void DetectorImpl::notifyMainThreadConsecutiveError(
    HostSharedPtr host, envoy::data::cluster::v3::OutlierEjectionType type) {
  // This event will come from all threads, so we synchronize with a post to the main thread.
  // NOTE: Unfortunately consecutive errors are complicated from a threading perspective because
  //       we catch consecutive errors on worker threads and then post back to the main thread.
  //       Clusters can get removed, and this means there is a race condition with this
  //       reverse post. The way we handle this is as follows:
  //       1) The only strong pointer to the detector is owned by the cluster.
  //       2) We post a weak pointer to the main thread.
  //       3) If when running on the main thread the weak pointer can be converted to a strong
  //          pointer, the detector/cluster must still exist so we can safely fire callbacks.
  //          Otherwise we do nothing since the detector/cluster is already gone.
  std::weak_ptr<DetectorImpl> weak_this = shared_from_this();
  dispatcher_.post([weak_this, host, type]() -> void {
    std::shared_ptr<DetectorImpl> shared_this = weak_this.lock();
    if (shared_this) {
      shared_this->onConsecutiveErrorWorker(host, type);
    }
  });
}

void DetectorImpl::onConsecutive5xx(HostSharedPtr host) {
  notifyMainThreadConsecutiveError(host, envoy::data::cluster::v3::CONSECUTIVE_5XX);
}

void DetectorImpl::onConsecutiveGatewayFailure(HostSharedPtr host) {
  notifyMainThreadConsecutiveError(host, envoy::data::cluster::v3::CONSECUTIVE_GATEWAY_FAILURE);
}

void DetectorImpl::onConsecutiveLocalOriginFailure(HostSharedPtr host) {
  notifyMainThreadConsecutiveError(host,
                                   envoy::data::cluster::v3::CONSECUTIVE_LOCAL_ORIGIN_FAILURE);
}

void DetectorImpl::notifyMainThreadHostDegraded(HostSharedPtr host) {
  // This event will come from all threads, so we synchronize with a post to the main thread.
  // Similar to consecutive error handling, we use weak pointers to handle the case where
  // the cluster/detector is destroyed before the callback runs.
  std::weak_ptr<DetectorImpl> weak_this = shared_from_this();
  dispatcher_.post([weak_this, host]() -> void {
    std::shared_ptr<DetectorImpl> shared_this = weak_this.lock();
    if (shared_this) {
      shared_this->setHostDegradedMainThread(host);
    }
  });
}

void DetectorImpl::setHostDegraded(HostSharedPtr host) {
  // Only mark as degraded if the feature is enabled
  if (!config_.detectDegraded()) {
    return;
  }
  notifyMainThreadHostDegraded(host);
}

void DetectorImpl::setHostDegradedMainThread(HostSharedPtr host) {
  // The host may have been removed from host_monitors_ between the worker thread
  // posting this degrade event and the main thread running it; if so, ignore it
  // (mirrors the guard in the eject path) so host_monitors_[host] does not
  // default-insert a null monitor that is then dereferenced.
  if (!host_monitors_.contains(host)) {
    return;
  }
  if (!host->healthFlagGet(Host::HealthFlag::DEGRADED_OUTLIER_DETECTION)) {
    updateDetectedEjectionStats(envoy::data::cluster::v3::DEGRADED);

    // Use the degrade() method which tracks timing
    host_monitors_[host]->degrade(time_source_.monotonicTime());

    const std::chrono::milliseconds base_eject_time = std::chrono::milliseconds(
        runtime_.snapshot().getInteger(BaseEjectionTimeMsRuntime, config_.baseEjectionTimeMs()));
    const std::chrono::milliseconds max_eject_time = std::chrono::milliseconds(
        runtime_.snapshot().getInteger(MaxEjectionTimeMsRuntime, config_.maxEjectionTimeMs()));

    // Generate random jitter to prevent connection storms when hosts undegrade
    const uint64_t max_eject_time_jitter = runtime_.snapshot().getInteger(
        MaxEjectionTimeJitterMsRuntime, config_.maxEjectionTimeJitterMs());
    const std::chrono::milliseconds jitter =
        std::chrono::milliseconds(random_generator_() % (max_eject_time_jitter + 1));
    host_monitors_[host]->setJitter(jitter);

    if ((host_monitors_[host]->degradeTimeBackoff() * base_eject_time) <
        (max_eject_time + base_eject_time)) {
      host_monitors_[host]->degradeTimeBackoff()++;
    }

    // Log degradation event
    // Use DEGRADED type to distinguish from actual ejections
    // The enforced=true since degradation is always enforced (host is deprioritized)
    if (event_logger_) {
      event_logger_->logEject(host, *this, envoy::data::cluster::v3::DEGRADED, true);
    }

    runCallbacks(host);
  }
}

void DetectorImpl::onConsecutiveErrorWorker(HostSharedPtr host,
                                            envoy::data::cluster::v3::OutlierEjectionType type) {
  // Ejections come in cross thread. There is a chance that the host has already been removed from
  // the set. If so, just ignore it.
  if (!host_monitors_.contains(host)) {
    return;
  }
  if (host->healthFlagGet(Host::HealthFlag::FAILED_OUTLIER_CHECK)) {
    return;
  }

  // We also reset the appropriate counter here to allow the monitor to detect a bout of consecutive
  // error responses even if the monitor is not charged with an interleaved non-error code.
  updateDetectedEjectionStats(type);
  ejectHost(host, type);

  // reset counters
  switch (type) {
    PANIC_ON_PROTO_ENUM_SENTINEL_VALUES;
  case envoy::data::cluster::v3::SUCCESS_RATE:
    FALLTHRU;
  case envoy::data::cluster::v3::SUCCESS_RATE_LOCAL_ORIGIN:
    FALLTHRU;
  case envoy::data::cluster::v3::FAILURE_PERCENTAGE:
    FALLTHRU;
  case envoy::data::cluster::v3::FAILURE_PERCENTAGE_LOCAL_ORIGIN:
    FALLTHRU;
  case envoy::data::cluster::v3::DEGRADED:
    IS_ENVOY_BUG("unexpected non-consecutive error");
    return;
  case envoy::data::cluster::v3::CONSECUTIVE_5XX:
    stats_.ejections_consecutive_5xx_.inc(); // Deprecated
    host_monitors_[host]->resetConsecutive5xx();
    break;
  case envoy::data::cluster::v3::CONSECUTIVE_GATEWAY_FAILURE:
    host_monitors_[host]->resetConsecutiveGatewayFailure();
    break;
  case envoy::data::cluster::v3::CONSECUTIVE_LOCAL_ORIGIN_FAILURE:
    host_monitors_[host]->resetConsecutiveLocalOriginFailure();
    host_monitors_[host]->resetConsecutiveLocalOriginRequestFailure();
    break;
  }
}

DetectorImpl::EjectionPair DetectorImpl::successRateEjectionThreshold(
    double success_rate_sum, const std::vector<HostSuccessRatePair>& valid_success_rate_hosts,
    double success_rate_stdev_factor) {
  // This function is using mean and standard deviation as statistical measures for outlier
  // detection. First the mean is calculated by dividing the sum of success rate data over the
  // number of data points. Then variance is calculated by taking the mean of the
  // squared difference of data points to the mean of the data. Then standard deviation is
  // calculated by taking the square root of the variance. Then the outlier threshold is
  // calculated as the difference between the mean and the product of the standard
  // deviation and a constant factor.
  //
  // For example with a data set that looks like success_rate_data = {50, 100, 100, 100, 100} the
  // math would work as follows:
  // success_rate_sum = 450
  // mean = 90
  // variance = 400
  // stdev = 20
  // threshold returned = 52
  double mean = success_rate_sum / valid_success_rate_hosts.size();
  double variance = 0;
  std::for_each(valid_success_rate_hosts.begin(), valid_success_rate_hosts.end(),
                [&variance, mean](HostSuccessRatePair v) {
                  variance += std::pow(v.success_rate_ - mean, 2);
                });
  variance /= valid_success_rate_hosts.size();
  double stdev = std::sqrt(variance);

  return {mean, (mean - (success_rate_stdev_factor * stdev))};
}

void DetectorImpl::processSuccessRateEjections(
    DetectorHostMonitor::SuccessRateMonitorType monitor_type) {
  uint64_t success_rate_minimum_hosts = runtime_.snapshot().getInteger(
      SuccessRateMinimumHostsRuntime, config_.successRateMinimumHosts());
  uint64_t success_rate_request_volume = runtime_.snapshot().getInteger(
      SuccessRateRequestVolumeRuntime, config_.successRateRequestVolume());
  uint64_t failure_percentage_minimum_hosts = runtime_.snapshot().getInteger(
      FailurePercentageMinimumHostsRuntime, config_.failurePercentageMinimumHosts());
  uint64_t failure_percentage_request_volume = runtime_.snapshot().getInteger(
      FailurePercentageRequestVolumeRuntime, config_.failurePercentageRequestVolume());

  std::vector<HostSuccessRatePair> valid_success_rate_hosts;
  std::vector<HostSuccessRatePair> valid_failure_percentage_hosts;
  double success_rate_sum = 0;

  // Reset the Detector's success rate mean and stdev.
  getSRNums(monitor_type) = {-1, -1};

  // Exit early if there are not enough hosts.
  if (host_monitors_.size() < success_rate_minimum_hosts &&
      host_monitors_.size() < failure_percentage_minimum_hosts) {
    return;
  }

  // reserve upper bound of vector size to avoid reallocation.
  valid_success_rate_hosts.reserve(host_monitors_.size());
  valid_failure_percentage_hosts.reserve(host_monitors_.size());

  for (const auto& host : host_monitors_) {
    // Don't do work if the host is already ejected.
    if (!host.first->healthFlagGet(Host::HealthFlag::FAILED_OUTLIER_CHECK)) {
      std::optional<std::pair<double, uint64_t>> host_success_rate_and_volume =
          host.second->getSRMonitor(monitor_type)
              .successRateAccumulator()
              .getSuccessRateAndVolume();

      if (!host_success_rate_and_volume) {
        continue;
      }
      double success_rate = host_success_rate_and_volume.value().first;
      double request_volume = host_success_rate_and_volume.value().second;

      if (request_volume >=
          std::min(success_rate_request_volume, failure_percentage_request_volume)) {
        host.second->successRate(monitor_type, success_rate);
      }

      if (request_volume >= success_rate_request_volume) {
        valid_success_rate_hosts.emplace_back(HostSuccessRatePair(host.first, success_rate));
        success_rate_sum += success_rate;
      }
      if (request_volume >= failure_percentage_request_volume) {
        valid_failure_percentage_hosts.emplace_back(HostSuccessRatePair(host.first, success_rate));
      }
    }
  }

  if (!valid_success_rate_hosts.empty() &&
      valid_success_rate_hosts.size() >= success_rate_minimum_hosts) {
    const double success_rate_stdev_factor =
        runtime_.snapshot().getInteger(SuccessRateStdevFactorRuntime,
                                       config_.successRateStdevFactor()) /
        1000.0;
    getSRNums(monitor_type) = successRateEjectionThreshold(
        success_rate_sum, valid_success_rate_hosts, success_rate_stdev_factor);
    const double success_rate_ejection_threshold = getSRNums(monitor_type).ejection_threshold_;
    for (const auto& host_success_rate_pair : valid_success_rate_hosts) {
      if (host_success_rate_pair.success_rate_ < success_rate_ejection_threshold) {
        stats_.ejections_success_rate_.inc(); // Deprecated.
        const envoy::data::cluster::v3::OutlierEjectionType type =
            host_monitors_[host_success_rate_pair.host_]
                ->getSRMonitor(monitor_type)
                .getEjectionType();
        updateDetectedEjectionStats(type);
        ejectHost(host_success_rate_pair.host_, type);
      }
    }
  }

  if (!valid_failure_percentage_hosts.empty() &&
      valid_failure_percentage_hosts.size() >= failure_percentage_minimum_hosts) {
    const double failure_percentage_threshold = runtime_.snapshot().getInteger(
        FailurePercentageThresholdRuntime, config_.failurePercentageThreshold());

    for (const auto& host_success_rate_pair : valid_failure_percentage_hosts) {
      if ((100.0 - host_success_rate_pair.success_rate_) >= failure_percentage_threshold) {
        // We should eject.

        // The ejection type returned by the SuccessRateMonitor's getEjectionType() will be a
        // SUCCESS_RATE type, so we need to figure it out for ourselves.
        const envoy::data::cluster::v3::OutlierEjectionType type =
            (monitor_type == DetectorHostMonitor::SuccessRateMonitorType::ExternalOrigin)
                ? envoy::data::cluster::v3::FAILURE_PERCENTAGE
                : envoy::data::cluster::v3::FAILURE_PERCENTAGE_LOCAL_ORIGIN;
        updateDetectedEjectionStats(type);
        ejectHost(host_success_rate_pair.host_, type);
      }
    }
  }
}

void DetectorImpl::onIntervalTimer() {
  MonotonicTime now = time_source_.monotonicTime();

  for (auto host : host_monitors_) {
    checkHostForUneject(host.first, host.second, now);
    checkHostForUndegrade(host.first, host.second, now);

    // Need to update the writer bucket to keep the data valid.
    host.second->updateCurrentSuccessRateBucket();
    // Refresh host success rate stat for the /clusters endpoint. If there is a new valid value, it
    // will get updated in processSuccessRateEjections().
    host.second->successRate(DetectorHostMonitor::SuccessRateMonitorType::LocalOrigin, -1);
    host.second->successRate(DetectorHostMonitor::SuccessRateMonitorType::ExternalOrigin, -1);
  }

  processSuccessRateEjections(DetectorHostMonitor::SuccessRateMonitorType::ExternalOrigin);
  processSuccessRateEjections(DetectorHostMonitor::SuccessRateMonitorType::LocalOrigin);

  // Decrement time backoff for all hosts which have not been ejected.
  for (auto host : host_monitors_) {
    if (!host.first->healthFlagGet(Host::HealthFlag::FAILED_OUTLIER_CHECK)) {
      auto& monitor = host.second;
      // Node is healthy and was not ejected since the last check.
      if (monitor->lastUnejectionTime().has_value() &&
          ((now - monitor->lastUnejectionTime().value()) >=
           std::chrono::milliseconds(
               runtime_.snapshot().getInteger(IntervalMsRuntime, config_.intervalMs())))) {
        if (monitor->ejectTimeBackoff() != 0) {
          monitor->ejectTimeBackoff()--;
        }
      }
    }
  }

  // Decrement degrade backoff for all hosts which have not been degraded.
  // Uses the same algorithm as ejection backoff.
  for (auto host : host_monitors_) {
    if (!host.first->healthFlagGet(Host::HealthFlag::DEGRADED_OUTLIER_DETECTION)) {
      auto& monitor = host.second;
      // Node is healthy and was not degraded since the last check.
      if (monitor->lastUndegradedTime().has_value() &&
          ((now - monitor->lastUndegradedTime().value()) >=
           std::chrono::milliseconds(
               runtime_.snapshot().getInteger(IntervalMsRuntime, config_.intervalMs())))) {
        if (monitor->degradeTimeBackoff() != 0) {
          monitor->degradeTimeBackoff()--;
        }
      }
    }
  }

  armIntervalTimer();
}

void DetectorImpl::runCallbacks(HostSharedPtr host) {
  for (const ChangeStateCb& cb : callbacks_) {
    cb(host);
  }
}

void EventLoggerImpl::logEject(const HostDescriptionConstSharedPtr& host, Detector& detector,
                               envoy::data::cluster::v3::OutlierEjectionType type, bool enforced) {
  envoy::data::cluster::v3::OutlierDetectionEvent event;
  event.set_type(type);

  std::optional<MonotonicTime> time = host->outlierDetector().lastUnejectionTime();
  setCommonEventParams(event, host, time);

  event.set_action(envoy::data::cluster::v3::EJECT);

  event.set_enforced(enforced);

  if ((type == envoy::data::cluster::v3::SUCCESS_RATE) ||
      (type == envoy::data::cluster::v3::SUCCESS_RATE_LOCAL_ORIGIN)) {
    const DetectorHostMonitor::SuccessRateMonitorType monitor_type =
        (type == envoy::data::cluster::v3::SUCCESS_RATE)
            ? DetectorHostMonitor::SuccessRateMonitorType::ExternalOrigin
            : DetectorHostMonitor::SuccessRateMonitorType::LocalOrigin;
    event.mutable_eject_success_rate_event()->set_cluster_average_success_rate(
        detector.successRateAverage(monitor_type));
    event.mutable_eject_success_rate_event()->set_cluster_success_rate_ejection_threshold(
        detector.successRateEjectionThreshold(monitor_type));
    event.mutable_eject_success_rate_event()->set_host_success_rate(
        host->outlierDetector().successRate(monitor_type));
  } else if ((type == envoy::data::cluster::v3::FAILURE_PERCENTAGE) ||
             (type == envoy::data::cluster::v3::FAILURE_PERCENTAGE_LOCAL_ORIGIN)) {
    const DetectorHostMonitor::SuccessRateMonitorType monitor_type =
        (type == envoy::data::cluster::v3::FAILURE_PERCENTAGE)
            ? DetectorHostMonitor::SuccessRateMonitorType::ExternalOrigin
            : DetectorHostMonitor::SuccessRateMonitorType::LocalOrigin;
    event.mutable_eject_failure_percentage_event()->set_host_success_rate(
        host->outlierDetector().successRate(monitor_type));
  } else {
    event.mutable_eject_consecutive_event();
  }

  std::string json;
#ifdef ENVOY_ENABLE_YAML
  json = MessageUtil::getJsonStringFromMessageOrError(event, /* pretty_print */ false,
                                                      /* always_print_primitive_fields */ true);
#else
  IS_ENVOY_BUG("attempting outlier logging with JSON support removed");
#endif
  file_->write(fmt::format("{}\n", json));
}

void EventLoggerImpl::logUneject(const HostDescriptionConstSharedPtr& host) {
  envoy::data::cluster::v3::OutlierDetectionEvent event;

  std::optional<MonotonicTime> time = host->outlierDetector().lastEjectionTime();
  setCommonEventParams(event, host, time);

  event.set_action(envoy::data::cluster::v3::UNEJECT);

  std::string json;
#ifdef ENVOY_ENABLE_YAML
  json = MessageUtil::getJsonStringFromMessageOrError(event, /* pretty_print */ false,
                                                      /* always_print_primitive_fields */ true);
#else
  IS_ENVOY_BUG("attempting outlier logging with JSON support removed");
#endif
  file_->write(fmt::format("{}\n", json));
}

void EventLoggerImpl::setCommonEventParams(envoy::data::cluster::v3::OutlierDetectionEvent& event,
                                           const HostDescriptionConstSharedPtr& host,
                                           std::optional<MonotonicTime> time) {
  MonotonicTime monotonic_now = time_source_.monotonicTime();
  if (time) {
    std::chrono::seconds secsFromLastAction =
        std::chrono::duration_cast<std::chrono::seconds>(monotonic_now - time.value());
    event.mutable_secs_since_last_action()->set_value(secsFromLastAction.count());
  }
  event.set_cluster_name(host->cluster().name());
  event.set_upstream_url(host->address()->asString());
  event.set_num_ejections(host->outlierDetector().numEjections());
  TimestampUtil::systemClockToTimestamp(time_source_.systemTime(), *event.mutable_timestamp());
}

SuccessRateAccumulatorBucket* SuccessRateAccumulator::updateCurrentWriter() {
  // Right now current is being written to and backup is not. Flush the backup and swap.
  backup_success_rate_bucket_->success_request_counter_ = 0;
  backup_success_rate_bucket_->total_request_counter_ = 0;

  current_success_rate_bucket_.swap(backup_success_rate_bucket_);

  return current_success_rate_bucket_.get();
}

std::optional<std::pair<double, uint64_t>> SuccessRateAccumulator::getSuccessRateAndVolume() {
  if (!backup_success_rate_bucket_->total_request_counter_) {
    return std::nullopt;
  }

  double success_rate = backup_success_rate_bucket_->success_request_counter_ * 100.0 /
                        backup_success_rate_bucket_->total_request_counter_;

  return {{success_rate, backup_success_rate_bucket_->total_request_counter_}};
}

} // namespace Outlier
} // namespace Upstream
} // namespace Envoy
