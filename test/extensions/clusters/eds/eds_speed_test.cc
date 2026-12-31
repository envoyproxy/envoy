// Note: this should be run with --compilation_mode=opt, and would benefit from a
// quiescent system with disabled cstate power management.

#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/core/v3/health_check.pb.h"
#include "envoy/config/endpoint/v3/endpoint.pb.h"
#include "envoy/config/endpoint/v3/endpoint_components.pb.h"
#include "envoy/config/xds_config_tracker.h"
#include "envoy/config/xds_resources_delegate.h"
#include "envoy/service/discovery/v3/discovery.pb.h"
#include "envoy/stats/scope.h"

#include "source/common/config/metadata.h"
#include "source/common/config/protobuf_link_hacks.h"
#include "source/common/config/utility.h"
#include "source/common/singleton/manager_impl.h"
#include "source/extensions/clusters/eds/eds.h"
#include "source/extensions/config_subscription/grpc/grpc_mux_impl.h"
#include "source/extensions/config_subscription/grpc/grpc_subscription_impl.h"
#include "source/extensions/config_subscription/grpc/xds_mux/grpc_mux_impl.h"
#include "source/server/transport_socket_config_impl.h"

#include "test/benchmark/main.h"
#include "test/common/upstream/utility.h"
#include "test/mocks/config/custom_config_validators.h"
#include "test/mocks/local_info/mocks.h"
#include "test/mocks/protobuf/mocks.h"
#include "test/mocks/server/admin.h"
#include "test/mocks/server/options.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "benchmark/benchmark.h"

using ::benchmark::State;
using Envoy::benchmark::skipExpensiveBenchmarks;

namespace Envoy {
namespace Upstream {

class EdsSpeedTest {
public:
  EdsSpeedTest(State& state, bool use_unified_mux, bool reuse_unchanged_resources = false)
      : state_(state), use_unified_mux_(use_unified_mux),
        type_url_("type.googleapis.com/envoy.config.endpoint.v3.ClusterLoadAssignment"),
        subscription_stats_(Config::Utility::generateStats(scope_)),
        async_client_(new Grpc::MockAsyncClient()),
        config_validators_(std::make_unique<NiceMock<Config::MockCustomConfigValidators>>()) {
    auto backoff_strategy = std::make_unique<JitteredExponentialBackOffStrategy>(
        Config::SubscriptionFactory::RetryInitialDelayMs,
        Config::SubscriptionFactory::RetryMaxDelayMs, random_);
    Config::GrpcMuxContext grpc_mux_context{
        /*async_client_=*/std::unique_ptr<Grpc::MockAsyncClient>(async_client_),
        /*failover_async_client_=*/nullptr,
        /*dispatcher_=*/server_context_.dispatcher_,
        /*service_method_=*/
        *Protobuf::DescriptorPool::generated_pool()->FindMethodByName(
            "envoy.service.endpoint.v3.EndpointDiscoveryService.StreamEndpoints"),
        /*local_info_=*/local_info_,
        /*rate_limit_settings_=*/{},
        /*scope_=*/scope_,
        /*config_validators_=*/std::move(config_validators_),
        /*xds_resources_delegate_=*/Config::XdsResourcesDelegateOptRef(),
        /*xds_config_tracker_=*/Config::XdsConfigTrackerOptRef(),
        /*backoff_strategy_=*/std::move(backoff_strategy),
        /*target_xds_authority_=*/"",
        /*eds_resources_cache_=*/nullptr,
        /*skip_subsequent_node_=*/true,
        /*load_stats_reporter_factory_=*/nullptr,
        /*reuse_unchanged_resources_=*/reuse_unchanged_resources};
    if (use_unified_mux_) {
      grpc_mux_ = std::make_shared<Config::XdsMux::GrpcMuxSotw>(grpc_mux_context);
    } else {
      grpc_mux_ = std::make_shared<Config::GrpcMuxImpl>(grpc_mux_context);
    }
    resetCluster(R"EOF(
      name: name
      connect_timeout: 0.25s
      type: EDS
      eds_cluster_config:
        service_name: fare
        eds_config:
          api_config_source:
            cluster_names:
            - eds
            refresh_delay: 1s
    )EOF",
                 Envoy::Upstream::Cluster::InitializePhase::Secondary);

    EXPECT_CALL(*server_context_.cluster_manager_.subscription_factory_.subscription_, start(_));
    cluster_->initialize([this] {
      initialized_ = true;
      return absl::OkStatus();
    });
    EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(testing::Return(&async_stream_));
    subscription_->start({"fare"});
  }

  void resetCluster(const std::string& yaml_config, Cluster::InitializePhase initialize_phase) {
    local_info_.node_.mutable_locality()->set_zone("us-east-1a");
    eds_cluster_ = parseClusterFromV3Yaml(yaml_config);

    Envoy::Upstream::ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr,
                                                               false);

    cluster_ = *EdsClusterImpl::create(eds_cluster_, factory_context);
    EXPECT_EQ(initialize_phase, cluster_->initializePhase());
    eds_callbacks_ = server_context_.cluster_manager_.subscription_factory_.callbacks_;
    subscription_ = std::make_unique<Config::GrpcSubscriptionImpl>(
        grpc_mux_, *eds_callbacks_, resource_decoder_, subscription_stats_, type_url_,
        server_context_.dispatcher_, std::chrono::milliseconds(), false,
        Config::SubscriptionOptions());
  }

  // Set up an EDS config with multiple priorities, localities, weights and make sure
  // they are loaded as expected.
  void priorityAndLocalityWeightedHelper(bool ignore_unknown_dynamic_fields, size_t num_hosts,
                                         bool healthy, absl::string_view metadata_version = "",
                                         bool distinct_metadata = false, bool timed = true) {
    state_.PauseTiming();

    // Every endpoint gets the same metadata, as the endpoints of one workload do, and with
    // distinct_metadata each endpoint also gets its own pod name.
    envoy::config::core::v3::Metadata metadata;
    if (!metadata_version.empty()) {
      Config::Metadata::mutableMetadataValue(metadata, "envoy.lb", "version")
          .set_string_value(std::string(metadata_version));
      Config::Metadata::mutableMetadataValue(metadata, "envoy.lb", "canary").set_bool_value(false);
      Config::Metadata::mutableMetadataValue(metadata, "envoy.lb", "zone")
          .set_string_value("us-east-1a");
      Config::Metadata::mutableMetadataValue(metadata, "istio", "workload")
          .set_string_value("reviews-v1");
      Config::Metadata::mutableMetadataValue(metadata, "istio", "namespace")
          .set_string_value("bookinfo");
      Config::Metadata::mutableMetadataValue(metadata, "istio", "service_account")
          .set_string_value("bookinfo-reviews");
    }

    envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
    cluster_load_assignment.set_cluster_name("fare");

    // Add a whole bunch of hosts in a single place:
    auto* endpoints = cluster_load_assignment.add_endpoints();
    endpoints->set_priority(1);
    auto* locality = endpoints->mutable_locality();
    locality->set_region("region");
    locality->set_zone("zone");
    locality->set_sub_zone("sub_zone");
    endpoints->mutable_load_balancing_weight()->set_value(1);

    uint32_t port = 1000;
    for (size_t i = 0; i < num_hosts; ++i) {
      auto* lb_endpoint = endpoints->add_lb_endpoints();
      if (!metadata_version.empty()) {
        *lb_endpoint->mutable_metadata() = metadata;
        if (distinct_metadata) {
          Config::Metadata::mutableMetadataValue(*lb_endpoint->mutable_metadata(), "istio", "pod")
              .set_string_value(fmt::format("reviews-v1-{:06}", i));
        }
      }
      if (healthy) {
        lb_endpoint->set_health_status(envoy::config::core::v3::HEALTHY);
      } else {
        lb_endpoint->set_health_status(envoy::config::core::v3::UNHEALTHY);
      }
      auto* socket_address =
          lb_endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address();
      socket_address->set_address("10.0.1." + std::to_string(i / 60000));
      socket_address->set_port_value((port + i) % 60000);
    }

    // this is what we're actually testing:
    validation_visitor_.setSkipValidation(ignore_unknown_dynamic_fields);

    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(type_url_);
    response->set_version_info(fmt::format("version-{}", version_++));
    auto* resource = response->mutable_resources()->Add();
    // Deterministic, so the same assignment always has the same bytes despite its metadata maps.
    resource->set_type_url(type_url_);
    resource->set_value(MessageUtil::serializeDeterministically(cluster_load_assignment));
    if (timed) {
      state_.ResumeTiming();
    }
    if (use_unified_mux_) {
      dynamic_cast<Config::XdsMux::GrpcMuxSotw&>(*grpc_mux_)
          .grpcStreamForTest()
          .onReceiveMessage(std::move(response));
    } else {
      dynamic_cast<Config::GrpcMuxImpl&>(*grpc_mux_)
          .grpcStreamForTest()
          .onReceiveMessage(std::move(response));
    }
    ASSERT(cluster_->prioritySet().hostSetsPerPriority()[1]->hostsPerLocality().get()[0].size() ==
           num_hosts);
    if (!timed) {
      state_.ResumeTiming();
    }
  }

  uint64_t reuseHits() { return stats_.counter("control_plane.resource_reuse_hit").value(); }

  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  Stats::TestUtil::TestStore& stats_ = server_context_.store_;

  State& state_;
  bool use_unified_mux_;
  const std::string type_url_;
  uint64_t version_{};
  bool initialized_{};
  Stats::Scope& scope_{*stats_.rootScope()};
  Config::SubscriptionStats subscription_stats_;
  envoy::config::cluster::v3::Cluster eds_cluster_;
  EdsClusterImplSharedPtr cluster_;
  Config::SubscriptionCallbacks* eds_callbacks_{};
  Config::OpaqueResourceDecoderSharedPtr resource_decoder_{std::make_shared<
      Config::OpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>>(
      validation_visitor_, "cluster_name")};
  NiceMock<Random::MockRandomGenerator> random_;
  NiceMock<LocalInfo::MockLocalInfo> local_info_;
  ProtobufMessage::MockValidationVisitor validation_visitor_;
  Grpc::MockAsyncClient* async_client_;
  Config::CustomConfigValidatorsPtr config_validators_;
  NiceMock<Grpc::MockAsyncStream> async_stream_;
  Config::GrpcMuxSharedPtr grpc_mux_;
  Config::GrpcSubscriptionImplPtr subscription_;
  NiceMock<AccessLog::MockAccessLogManager> access_log_manager_;
};

} // namespace Upstream
} // namespace Envoy

static void priorityAndLocalityWeighted(State& state) {
  Envoy::Thread::MutexBasicLockable lock;
  Envoy::Logger::Context logging_state(spdlog::level::warn,
                                       Envoy::Logger::Logger::DEFAULT_LOG_FORMAT, lock, false);
  for (auto _ : state) { // NOLINT: Silences warning about dead store
    Envoy::Upstream::EdsSpeedTest speed_test(state, state.range(2));
    // if we've been instructed to skip tests, only run once no matter the argument:
    uint32_t endpoints = skipExpensiveBenchmarks() ? 1 : state.range(1);

    speed_test.priorityAndLocalityWeightedHelper(state.range(0), endpoints, true);
  }
}

BENCHMARK(priorityAndLocalityWeighted)
    ->Ranges({{false, true}, {1, 100000}, {false, true}})
    ->Unit(benchmark::kMillisecond);

static void duplicateUpdate(State& state) {
  Envoy::Thread::MutexBasicLockable lock;
  Envoy::Logger::Context logging_state(spdlog::level::warn,
                                       Envoy::Logger::Logger::DEFAULT_LOG_FORMAT, lock, false);

  for (auto _ : state) { // NOLINT: Silences warning about dead store
    Envoy::Upstream::EdsSpeedTest speed_test(state, state.range(1));
    uint32_t endpoints = skipExpensiveBenchmarks() ? 1 : state.range(0);

    speed_test.priorityAndLocalityWeightedHelper(true, endpoints, true);
    speed_test.priorityAndLocalityWeightedHelper(true, endpoints, true);
  }
}

BENCHMARK(duplicateUpdate)->Ranges({{1, 100000}, {false, true}})->Unit(benchmark::kMillisecond);

static void duplicateUpdateWithEndpointMetadata(State& state) {
  Envoy::Thread::MutexBasicLockable lock;
  Envoy::Logger::Context logging_state(spdlog::level::warn,
                                       Envoy::Logger::Logger::DEFAULT_LOG_FORMAT, lock, false);

  for (auto _ : state) { // NOLINT: Silences warning about dead store
    Envoy::Upstream::EdsSpeedTest speed_test(state, state.range(1));
    uint32_t endpoints = skipExpensiveBenchmarks() ? 1 : state.range(0);

    speed_test.priorityAndLocalityWeightedHelper(true, endpoints, true, "v1.2.3", state.range(2));
    speed_test.priorityAndLocalityWeightedHelper(true, endpoints, true, "v1.2.3", state.range(2));
  }
}

BENCHMARK(duplicateUpdateWithEndpointMetadata)
    ->Ranges({{1, 100000}, {false, true}, {false, true}})
    ->Unit(benchmark::kMillisecond);

// Three identical pushes, so the last one compares against hosts that a previous unchanged push
// already kept.
static void repeatedUnchangedUpdate(State& state) {
  Envoy::Thread::MutexBasicLockable lock;
  Envoy::Logger::Context logging_state(spdlog::level::warn,
                                       Envoy::Logger::Logger::DEFAULT_LOG_FORMAT, lock, false);

  for (auto _ : state) { // NOLINT: Silences warning about dead store
    Envoy::Upstream::EdsSpeedTest speed_test(state, state.range(1));
    uint32_t endpoints = skipExpensiveBenchmarks() ? 1 : state.range(0);
    const absl::string_view metadata_version = state.range(2) ? "v1.2.3" : "";

    for (int push = 0; push < 3; ++push) {
      speed_test.priorityAndLocalityWeightedHelper(true, endpoints, true, metadata_version);
    }
  }
}

BENCHMARK(repeatedUnchangedUpdate)
    ->Ranges({{1, 100000}, {false, true}, {false, true}})
    ->Unit(benchmark::kMillisecond);

static void metadataOnlyUpdate(State& state) {
  Envoy::Thread::MutexBasicLockable lock;
  Envoy::Logger::Context logging_state(spdlog::level::warn,
                                       Envoy::Logger::Logger::DEFAULT_LOG_FORMAT, lock, false);

  for (auto _ : state) { // NOLINT: Silences warning about dead store
    Envoy::Upstream::EdsSpeedTest speed_test(state, state.range(1));
    uint32_t endpoints = skipExpensiveBenchmarks() ? 1 : state.range(0);

    speed_test.priorityAndLocalityWeightedHelper(true, endpoints, true, "v1.2.3", state.range(2));
    speed_test.priorityAndLocalityWeightedHelper(true, endpoints, true, "v1.2.4", state.range(2));
  }
}

BENCHMARK(metadataOnlyUpdate)
    ->Ranges({{1, 100000}, {false, true}, {false, true}})
    ->Unit(benchmark::kMillisecond);

// The resend of an assignment, unchanged or with every endpoint's metadata changed, with or
// without reuse_unchanged_resources.
static void reuseUnchangedResources(State& state) {
  Envoy::Thread::MutexBasicLockable lock;
  Envoy::Logger::Context logging_state(spdlog::level::warn,
                                       Envoy::Logger::Logger::DEFAULT_LOG_FORMAT, lock, false);

  for (auto _ : state) { // NOLINT: Silences warning about dead store
    state.PauseTiming();
    auto speed_test =
        std::make_unique<Envoy::Upstream::EdsSpeedTest>(state, state.range(1), state.range(2));
    state.ResumeTiming();
    uint32_t endpoints = skipExpensiveBenchmarks() ? 1 : state.range(0);

    // Only the resend is timed.
    speed_test->priorityAndLocalityWeightedHelper(false, endpoints, true, "v1.2.3", false,
                                                  /*timed=*/false);
    speed_test->priorityAndLocalityWeightedHelper(false, endpoints, true,
                                                  state.range(3) ? "v1.2.4" : "v1.2.3");
    state.PauseTiming();
    state.counters["reuse_hits"] = speed_test->reuseHits();
    speed_test.reset();
    state.ResumeTiming();
  }
}

// Endpoints, unified mux, reuse_unchanged_resources, every endpoint changed.
BENCHMARK(reuseUnchangedResources)
    ->ArgsProduct({{1, 100000}, {false, true}, {false, true}, {false, true}})
    ->Unit(benchmark::kMillisecond);

static void healthOnlyUpdate(State& state) {
  Envoy::Thread::MutexBasicLockable lock;
  Envoy::Logger::Context logging_state(spdlog::level::warn,
                                       Envoy::Logger::Logger::DEFAULT_LOG_FORMAT, lock, false);
  for (auto _ : state) { // NOLINT: Silences warning about dead store
    Envoy::Upstream::EdsSpeedTest speed_test(state, state.range(1));
    uint32_t endpoints = skipExpensiveBenchmarks() ? 1 : state.range(0);

    speed_test.priorityAndLocalityWeightedHelper(true, endpoints, true);
    speed_test.priorityAndLocalityWeightedHelper(true, endpoints, false);
  }
}

BENCHMARK(healthOnlyUpdate)->Ranges({{1, 100000}, {false, true}})->Unit(benchmark::kMillisecond);
