// Benchmark for multi-cluster SOTW and Delta xDS main-thread performance.
//
// Run with:
//   bazel run -c opt //test/extensions/clusters/eds:eds_multi_cluster_speed_test
//
// Models high-cluster-count Envoy workloads:
//   - Unified GrpcMuxSotw (with EdsResourcesCacheImpl enabled) vs GrpcMuxDelta
//   - Multiple EdsClusterImpl clusters (each with ~18 endpoints + lb metadata)
//   - Optional RingHash/Maglev load balancers attached to each cluster's PrioritySet
//   - discovery.v3.Resource wrapping with volatile per-push trace metadata
//   - WarningValidationVisitorImpl (ignore_unknown_dynamic_fields=false) vs
//     NullValidationVisitorImpl (ignore_unknown_dynamic_fields=true)

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/cluster/v3/cluster.pb.validate.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/endpoint/v3/endpoint.pb.h"
#include "envoy/config/endpoint/v3/endpoint.pb.validate.h"
#include "envoy/config/endpoint/v3/endpoint_components.pb.h"
#include "envoy/config/route/v3/route.pb.h"
#include "envoy/config/route/v3/route.pb.validate.h"
#include "envoy/config/xds_config_tracker.h"
#include "envoy/config/xds_resources_delegate.h"
#include "envoy/extensions/load_balancing_policies/maglev/v3/maglev.pb.h"
#include "envoy/extensions/load_balancing_policies/ring_hash/v3/ring_hash.pb.h"
#include "envoy/service/discovery/v3/discovery.pb.h"
#include "envoy/stats/scope.h"

#include "source/common/common/hash.h"
#include "source/common/config/decoded_resource_impl.h"
#include "source/common/config/metadata.h"
#include "source/common/config/opaque_resource_decoder_impl.h"
#include "source/common/config/protobuf_link_hacks.h"
#include "source/common/config/utility.h"
#include "source/common/protobuf/message_validator_impl.h"
#include "source/common/protobuf/utility.h"
#include "source/extensions/clusters/eds/eds.h"
#include "source/extensions/config_subscription/grpc/eds_resources_cache_impl.h"
#include "source/extensions/config_subscription/grpc/grpc_subscription_impl.h"
#include "source/extensions/config_subscription/grpc/xds_mux/grpc_mux_impl.h"
#include "source/extensions/load_balancing_policies/maglev/maglev_lb.h"
#include "source/extensions/load_balancing_policies/ring_hash/ring_hash_lb.h"
#include "source/server/transport_socket_config_impl.h"

#include "test/benchmark/main.h"
#include "test/common/upstream/utility.h"
#include "test/mocks/config/custom_config_validators.h"
#include "test/mocks/local_info/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "benchmark/benchmark.h"

using ::benchmark::State;
using ::Envoy::benchmark::skipExpensiveBenchmarks;
using ::testing::_;
using ::testing::NiceMock;
using ::testing::Return;

namespace Envoy {
namespace Upstream {
namespace {

constexpr absl::string_view kClaTypeUrl =
    "type.googleapis.com/envoy.config.endpoint.v3.ClusterLoadAssignment";
constexpr absl::string_view kClusterTypeUrl = "type.googleapis.com/envoy.config.cluster.v3.Cluster";
constexpr absl::string_view kRouteTypeUrl =
    "type.googleapis.com/envoy.config.route.v3.RouteConfiguration";

envoy::config::endpoint::v3::ClusterLoadAssignment
makeClusterLoadAssignment(const std::string& cluster_name, size_t cluster_idx,
                          size_t endpoints_per_cluster, uint32_t weight_bump = 0) {
  envoy::config::endpoint::v3::ClusterLoadAssignment cla;
  cla.set_cluster_name(cluster_name);

  constexpr size_t kNumLocalities = 3;
  const size_t per_locality =
      std::max<size_t>(1, (endpoints_per_cluster + kNumLocalities - 1) / kNumLocalities);
  size_t created = 0;
  for (size_t loc = 0; loc < kNumLocalities && created < endpoints_per_cluster; ++loc) {
    auto* locality_endpoints = cla.add_endpoints();
    locality_endpoints->set_priority(0);
    auto* locality = locality_endpoints->mutable_locality();
    locality->set_region("us-central1");
    locality->set_zone(absl::StrCat("us-central1-", loc));
    locality->set_sub_zone(absl::StrCat("subzone-", cluster_idx));
    locality_endpoints->mutable_load_balancing_weight()->set_value(100 + weight_bump);

    for (size_t e = 0; e < per_locality && created < endpoints_per_cluster; ++e, ++created) {
      auto* lb_endpoint = locality_endpoints->add_lb_endpoints();
      lb_endpoint->set_health_status(envoy::config::core::v3::HEALTHY);
      lb_endpoint->mutable_load_balancing_weight()->set_value(100 + weight_bump);
      auto* addr = lb_endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address();
      addr->set_address(absl::StrCat("10.", (cluster_idx / 250) % 250, ".", cluster_idx % 250, ".",
                                     (created % 250) + 1));
      addr->set_port_value(8080 + (created / 250));

      auto* meta = lb_endpoint->mutable_metadata();
      Config::Metadata::mutableMetadataValue(*meta, "envoy.lb", "zone")
          .set_string_value(absl::StrCat("us-central1-", loc));
      Config::Metadata::mutableMetadataValue(*meta, "envoy.lb", "backend_service")
          .set_string_value(cluster_name);
    }
  }
  return cla;
}

envoy::service::discovery::v3::Resource makeWrappedAnyResource(const std::string& name,
                                                               const std::string& version,
                                                               const Protobuf::Any& inner_any,
                                                               uint64_t trace_id) {
  envoy::service::discovery::v3::Resource resource;
  resource.set_name(name);
  resource.set_version(version);
  resource.mutable_resource()->CopyFrom(inner_any);

  // Volatile per-push metadata (e.g. xDS config tracker tracing metadata).
  Protobuf::Struct trace_struct;
  (*trace_struct.mutable_fields())["trace_event_id"].set_number_value(
      static_cast<double>(trace_id));
  auto& typed_meta = *resource.mutable_metadata()->mutable_typed_filter_metadata();
  std::ignore = typed_meta["envoy.xds_trace"].PackFrom(trace_struct);
  return resource;
}

envoy::service::discovery::v3::Resource makeWrappedResource(const std::string& name,
                                                            const std::string& version,
                                                            const Protobuf::Message& payload,
                                                            uint64_t trace_id) {
  Protobuf::Any inner_any;
  std::ignore = inner_any.PackFrom(payload);
  return makeWrappedAnyResource(name, version, inner_any, trace_id);
}

enum class LbMode : int64_t {
  kNone = 0,
  kRingHash1024 = 1,
  kRingHash4096 = 2,
  kMaglev65537 = 3,
};

enum class SotwOptMode : int64_t {
  kBaseline = 0,
  kReuseUnchanged = 1,
  kSkipUnchanged = 2,
};

// Lightweight ThreadAwareLoadBalancerBase subclass that counts refresh() calls.
class RefreshCountingLb : public ThreadAwareLoadBalancerBase {
public:
  RefreshCountingLb(const PrioritySet& priority_set, ClusterLbStats& stats,
                    Runtime::Loader& runtime, Random::RandomGenerator& random)
      : ThreadAwareLoadBalancerBase(priority_set, stats, runtime, random, 50, false, nullptr) {}

  uint64_t refresh_count_{0};

private:
  HashingLoadBalancerSharedPtr createLoadBalancer(const NormalizedHostWeightVector&, double,
                                                  double) override {
    ++refresh_count_;
    return nullptr;
  }
};

class MultiClusterEdsHarness {
public:
  MultiClusterEdsHarness(size_t num_clusters, size_t endpoints_per_cluster, bool use_delta_mux,
                         LbMode lb_mode, bool ignore_unknown_dynamic_fields, bool wrap_in_resource,
                         bool reuse_unchanged_resources = false)
      : num_clusters_(num_clusters), endpoints_per_cluster_(endpoints_per_cluster),
        use_delta_mux_(use_delta_mux), lb_mode_(lb_mode), wrap_in_resource_(wrap_in_resource),
        validation_visitor_(
            ignore_unknown_dynamic_fields
                ? static_cast<ProtobufMessage::ValidationVisitor&>(null_validation_visitor_)
                : static_cast<ProtobufMessage::ValidationVisitor&>(warning_validation_visitor_)),
        resource_decoder_(std::make_shared<Config::OpaqueResourceDecoderImpl<
                              envoy::config::endpoint::v3::ClusterLoadAssignment>>(
            validation_visitor_, "cluster_name")),
        subscription_stats_(Config::Utility::generateStats(scope_)),
        lb_stat_names_(stats_.symbolTable()), lb_stats_(lb_stat_names_, scope_),
        async_client_(new NiceMock<Grpc::MockAsyncClient>()),
        config_validators_(std::make_unique<NiceMock<Config::MockCustomConfigValidators>>()) {
    local_info_.node_.mutable_locality()->set_region("us-central1");
    local_info_.node_.mutable_locality()->set_zone("us-central1-a");

    auto eds_cache = std::make_unique<Config::EdsResourcesCacheImpl>(server_context_.dispatcher_);
    eds_resources_cache_ = eds_cache.get();
    ON_CALL(server_context_.cluster_manager_, edsResourcesCache())
        .WillByDefault(Return(makeOptRef<Config::EdsResourcesCache>(*eds_resources_cache_)));

    auto backoff_strategy = std::make_unique<JitteredExponentialBackOffStrategy>(
        Config::SubscriptionFactory::RetryInitialDelayMs,
        Config::SubscriptionFactory::RetryMaxDelayMs, random_);

    const std::string method_name =
        use_delta_mux_
            ? "envoy.service.discovery.v3.AggregatedDiscoveryService.DeltaAggregatedResources"
            : "envoy.service.discovery.v3.AggregatedDiscoveryService.StreamAggregatedResources";

    Config::GrpcMuxContext grpc_mux_context{
        /*async_client_=*/std::unique_ptr<Grpc::MockAsyncClient>(async_client_),
        /*failover_async_client_=*/nullptr,
        /*dispatcher_=*/server_context_.dispatcher_,
        /*service_method_=*/
        *Protobuf::DescriptorPool::generated_pool()->FindMethodByName(method_name),
        /*local_info_=*/local_info_,
        /*rate_limit_settings_=*/{},
        /*scope_=*/scope_,
        /*config_validators_=*/std::move(config_validators_),
        /*xds_resources_delegate_=*/Config::XdsResourcesDelegateOptRef(),
        /*xds_config_tracker_=*/Config::XdsConfigTrackerOptRef(),
        /*backoff_strategy_=*/std::move(backoff_strategy),
        /*target_xds_authority_=*/"",
        /*eds_resources_cache_=*/std::move(eds_cache),
        /*skip_subsequent_node_=*/true,
        /*load_stats_reporter_factory_=*/nullptr,
        /*reuse_unchanged_resources_=*/reuse_unchanged_resources};

    if (use_delta_mux_) {
      delta_mux_ = std::make_shared<Config::XdsMux::GrpcMuxDelta>(grpc_mux_context);
      grpc_mux_ = delta_mux_;
    } else {
      sotw_mux_ = std::make_shared<Config::XdsMux::GrpcMuxSotw>(grpc_mux_context);
      grpc_mux_ = sotw_mux_;
    }

    ON_CALL(*async_client_, startRaw(_, _, _, _)).WillByDefault(Return(&async_stream_));

    clusters_.reserve(num_clusters_);
    subscriptions_.reserve(num_clusters_);
    if (lb_mode_ != LbMode::kNone) {
      thread_aware_lbs_.reserve(num_clusters_);
      counting_lbs_.reserve(num_clusters_);
    }

    envoy::extensions::load_balancing_policies::ring_hash::v3::RingHash ring_hash_config;
    if (lb_mode_ == LbMode::kRingHash4096) {
      ring_hash_config.mutable_minimum_ring_size()->set_value(4096);
      ring_hash_config.mutable_maximum_ring_size()->set_value(8192);
    } else {
      ring_hash_config.mutable_minimum_ring_size()->set_value(1024);
      ring_hash_config.mutable_maximum_ring_size()->set_value(8192);
    }
    envoy::extensions::load_balancing_policies::maglev::v3::Maglev maglev_config;
    maglev_config.mutable_table_size()->set_value(65537);

    ClusterFactoryContextImpl factory_context(server_context_, nullptr, nullptr, false);

    for (size_t i = 0; i < num_clusters_; ++i) {
      const std::string name = absl::StrCat("cluster_", i);
      cluster_names_.push_back(name);

      envoy::config::cluster::v3::Cluster cluster_proto;
      cluster_proto.set_name(name);
      cluster_proto.set_type(envoy::config::cluster::v3::Cluster::EDS);
      cluster_proto.mutable_connect_timeout()->set_seconds(1);
      auto* eds_cfg = cluster_proto.mutable_eds_cluster_config();
      eds_cfg->set_service_name(name);
      eds_cfg->mutable_eds_config()->mutable_ads();
      eds_cfg->mutable_eds_config()->set_resource_api_version(envoy::config::core::v3::V3);

      auto cluster = *EdsClusterImpl::create(cluster_proto, factory_context);
      auto* callbacks = server_context_.cluster_manager_.subscription_factory_.callbacks_;
      auto sub = std::make_unique<Config::GrpcSubscriptionImpl>(
          grpc_mux_, *callbacks, resource_decoder_, subscription_stats_, std::string(kClaTypeUrl),
          server_context_.dispatcher_, std::chrono::milliseconds(0), /*is_aggregated=*/true,
          Config::SubscriptionOptions());

      cluster->initialize([] { return absl::OkStatus(); });
      sub->start({name});

      if (lb_mode_ == LbMode::kRingHash1024 || lb_mode_ == LbMode::kRingHash4096) {
        auto lb = std::make_unique<RingHashLoadBalancer>(cluster->prioritySet(), lb_stats_, scope_,
                                                         server_context_.runtime_loader_, random_,
                                                         50, ring_hash_config, nullptr);
        const absl::Status status = lb->initialize();
        RELEASE_ASSERT(status.ok(), std::string(status.message()));
        thread_aware_lbs_.push_back(std::move(lb));
      } else if (lb_mode_ == LbMode::kMaglev65537) {
        auto lb = std::make_unique<MaglevLoadBalancer>(cluster->prioritySet(), lb_stats_, scope_,
                                                       server_context_.runtime_loader_, random_, 50,
                                                       maglev_config, nullptr);
        const absl::Status status = lb->initialize();
        RELEASE_ASSERT(status.ok(), std::string(status.message()));
        thread_aware_lbs_.push_back(std::move(lb));
      }
      if (lb_mode_ != LbMode::kNone) {
        auto counter_lb = std::make_unique<RefreshCountingLb>(
            cluster->prioritySet(), lb_stats_, server_context_.runtime_loader_, random_);
        const absl::Status status = counter_lb->initialize();
        RELEASE_ASSERT(status.ok(), std::string(status.message()));
        counting_lbs_.push_back(std::move(counter_lb));
      }

      clusters_.push_back(std::move(cluster));
      subscriptions_.push_back(std::move(sub));
    }
    grpc_mux_->start();

    // Pre-build steady-state ClusterLoadAssignments and deterministic packed Any payloads.
    base_clas_.reserve(num_clusters_);
    packed_base_clas_.reserve(num_clusters_);
    for (size_t i = 0; i < num_clusters_; ++i) {
      base_clas_.push_back(makeClusterLoadAssignment(cluster_names_[i], i, endpoints_per_cluster_));
      Protobuf::Any packed;
      packed.set_type_url(std::string(kClaTypeUrl));
      packed.set_value(MessageUtil::serializeDeterministically(base_clas_.back()));
      packed_base_clas_.push_back(std::move(packed));
    }
  }

  // Builds a full SOTW DiscoveryResponse containing all K clusters.
  std::unique_ptr<envoy::service::discovery::v3::DiscoveryResponse>
  buildSotwFullResponse(uint64_t version_num) const {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(std::string(kClaTypeUrl));
    const std::string version = absl::StrCat("v-", version_num);
    response->set_version_info(version);
    response->set_nonce(absl::StrCat("n-", version_num));
    for (size_t i = 0; i < num_clusters_; ++i) {
      auto* any = response->add_resources();
      if (wrap_in_resource_) {
        auto wrapped =
            makeWrappedAnyResource(cluster_names_[i], version, packed_base_clas_[i], version_num);
        std::ignore = any->PackFrom(wrapped);
      } else {
        any->CopyFrom(packed_base_clas_[i]);
      }
    }
    return response;
  }

  // Builds a partial SOTW DiscoveryResponse containing only 1 changed cluster.
  std::unique_ptr<envoy::service::discovery::v3::DiscoveryResponse>
  buildSotwPartialSingleClusterResponse(size_t cluster_idx, uint64_t version_num,
                                        uint32_t weight_bump) const {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(std::string(kClaTypeUrl));
    const std::string version = absl::StrCat("v-", version_num);
    response->set_version_info(version);
    response->set_nonce(absl::StrCat("n-", version_num));
    auto cla = makeClusterLoadAssignment(cluster_names_[cluster_idx], cluster_idx,
                                         endpoints_per_cluster_, weight_bump);
    auto* any = response->add_resources();
    if (wrap_in_resource_) {
      auto wrapped = makeWrappedResource(cluster_names_[cluster_idx], version, cla, version_num);
      std::ignore = any->PackFrom(wrapped);
    } else {
      std::ignore = any->PackFrom(cla);
    }
    return response;
  }

  // Builds a full DeltaDiscoveryResponse containing all K clusters.
  std::unique_ptr<envoy::service::discovery::v3::DeltaDiscoveryResponse>
  buildDeltaFullResponse(uint64_t version_num) const {
    auto response = std::make_unique<envoy::service::discovery::v3::DeltaDiscoveryResponse>();
    response->set_type_url(std::string(kClaTypeUrl));
    const std::string version = absl::StrCat("v-", version_num);
    response->set_system_version_info(version);
    response->set_nonce(absl::StrCat("n-", version_num));
    for (size_t i = 0; i < num_clusters_; ++i) {
      *response->add_resources() =
          makeWrappedResource(cluster_names_[i], version, base_clas_[i], version_num);
    }
    return response;
  }

  // Builds an incremental DeltaDiscoveryResponse containing only 1 changed cluster.
  std::unique_ptr<envoy::service::discovery::v3::DeltaDiscoveryResponse>
  buildDeltaSingleClusterResponse(size_t cluster_idx, uint64_t version_num,
                                  uint32_t weight_bump) const {
    auto response = std::make_unique<envoy::service::discovery::v3::DeltaDiscoveryResponse>();
    response->set_type_url(std::string(kClaTypeUrl));
    const std::string version = absl::StrCat("v-", version_num);
    response->set_system_version_info(version);
    response->set_nonce(absl::StrCat("n-", version_num));
    auto cla = makeClusterLoadAssignment(cluster_names_[cluster_idx], cluster_idx,
                                         endpoints_per_cluster_, weight_bump);
    *response->add_resources() =
        makeWrappedResource(cluster_names_[cluster_idx], version, cla, version_num);
    return response;
  }

  void pushSotw(std::unique_ptr<envoy::service::discovery::v3::DiscoveryResponse> response) {
    sotw_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
  }

  void pushDelta(std::unique_ptr<envoy::service::discovery::v3::DeltaDiscoveryResponse> response) {
    delta_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
  }

  uint64_t totalUpdateSuccess() const { return subscription_stats_.update_success_.value(); }

  uint64_t totalUpdateEmpty() const {
    uint64_t sum = 0;
    for (const auto& c : clusters_) {
      sum += c->info()->configUpdateStats().update_empty_.value();
    }
    return sum;
  }

  uint64_t totalUpdateNoRebuild() const {
    uint64_t sum = 0;
    for (const auto& c : clusters_) {
      sum += c->info()->configUpdateStats().update_no_rebuild_.value();
    }
    return sum;
  }

  uint64_t totalLbRefreshes() const {
    uint64_t sum = 0;
    for (const auto& lb : counting_lbs_) {
      sum += lb->refresh_count_;
    }
    return sum;
  }

  size_t totalHosts() const {
    size_t sum = 0;
    for (const auto& c : clusters_) {
      if (!c->prioritySet().hostSetsPerPriority().empty()) {
        sum += c->prioritySet().hostSetsPerPriority()[0]->hosts().size();
      }
    }
    return sum;
  }

private:
  const size_t num_clusters_;
  const size_t endpoints_per_cluster_;
  const bool use_delta_mux_;
  const LbMode lb_mode_;
  const bool wrap_in_resource_;

  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  Stats::TestUtil::TestStore& stats_ = server_context_.store_;
  Stats::Scope& scope_{*stats_.rootScope()};
  ProtobufMessage::NullValidationVisitorImpl null_validation_visitor_;
  ProtobufMessage::WarningValidationVisitorImpl warning_validation_visitor_;
  ProtobufMessage::ValidationVisitor& validation_visitor_;
  Config::OpaqueResourceDecoderSharedPtr resource_decoder_;
  Config::SubscriptionStats subscription_stats_;
  ClusterLbStatNames lb_stat_names_;
  ClusterLbStats lb_stats_;
  NiceMock<Random::MockRandomGenerator> random_;
  NiceMock<LocalInfo::MockLocalInfo> local_info_;
  NiceMock<Grpc::MockAsyncClient>* async_client_;
  NiceMock<Grpc::MockAsyncStream> async_stream_;
  Config::CustomConfigValidatorsPtr config_validators_;
  Config::EdsResourcesCacheImpl* eds_resources_cache_{nullptr};
  std::shared_ptr<Config::XdsMux::GrpcMuxSotw> sotw_mux_;
  std::shared_ptr<Config::XdsMux::GrpcMuxDelta> delta_mux_;
  Config::GrpcMuxSharedPtr grpc_mux_;

  std::vector<std::string> cluster_names_;
  std::vector<envoy::config::endpoint::v3::ClusterLoadAssignment> base_clas_;
  std::vector<Protobuf::Any> packed_base_clas_;
  std::vector<EdsClusterImplSharedPtr> clusters_;
  std::vector<Config::GrpcSubscriptionImplPtr> subscriptions_;
  std::vector<std::unique_ptr<ThreadAwareLoadBalancerBase>> thread_aware_lbs_;
  std::vector<std::unique_ptr<RefreshCountingLb>> counting_lbs_;
};

// 1. Full SOTW EDS push (unchanged): measures a single full snapshot over K
// clusters x 18 endpoints across optimization modes and wrapped vs unwrapped payloads.
// Args: {num_clusters, lb_mode (0=None,1=RingHash1024,2=RingHash4096,3=Maglev65537),
//        ignore_unknown_dynamic_fields, opt_mode (0=Baseline,1=ReuseUnchanged,2=SkipUnchanged),
//        wrap_in_resource (0=unwrapped,1=wrapped)}
static void BM_SotwFullPushUnchanged(State& state) {
  Thread::MutexBasicLockable lock;
  Logger::Context logging_state(spdlog::level::warn, Logger::Logger::DEFAULT_LOG_FORMAT, lock,
                                false);
  const size_t num_clusters = skipExpensiveBenchmarks() ? 2 : state.range(0);
  const LbMode lb_mode = static_cast<LbMode>(state.range(1));
  const bool ignore_unknown_dynamic_fields = state.range(2) != 0;
  const SotwOptMode opt_mode = static_cast<SotwOptMode>(state.range(3));
  const bool wrap_in_resource = state.range(4) != 0;
  constexpr size_t kEndpointsPerCluster = 18;

  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.sotw_skip_unchanged_resources",
                               opt_mode == SotwOptMode::kSkipUnchanged ? "true" : "false"}});

  MultiClusterEdsHarness harness(num_clusters, kEndpointsPerCluster, /*use_delta_mux=*/false,
                                 lb_mode, ignore_unknown_dynamic_fields, wrap_in_resource,
                                 /*reuse_unchanged_resources=*/opt_mode ==
                                     SotwOptMode::kReuseUnchanged);

  uint64_t version = 1;
  // Seed initial endpoints before timing steady-state unchanged SOTW pushes.
  harness.pushSotw(harness.buildSotwFullResponse(version++));
  RELEASE_ASSERT(harness.totalHosts() == num_clusters * kEndpointsPerCluster,
                 "unexpected host count");

  const uint64_t success_before = harness.totalUpdateSuccess();
  const uint64_t no_rebuild_before = harness.totalUpdateNoRebuild();
  const uint64_t lb_refreshes_before = harness.totalLbRefreshes();
  uint64_t pushes = 0;

  for (auto _ : state) {
    state.PauseTiming();
    auto resp = harness.buildSotwFullResponse(version++);
    state.ResumeTiming();
    harness.pushSotw(std::move(resp));
    ++pushes;
  }

  state.counters["clusters"] = static_cast<double>(num_clusters);
  state.counters["endpoints"] = static_cast<double>(num_clusters * kEndpointsPerCluster);
  state.counters["update_success_per_push"] =
      static_cast<double>(harness.totalUpdateSuccess() - success_before) /
      static_cast<double>(pushes);
  state.counters["no_rebuild_per_push"] =
      static_cast<double>(harness.totalUpdateNoRebuild() - no_rebuild_before) /
      static_cast<double>(pushes);
  state.counters["lb_refreshes_per_push"] =
      static_cast<double>(harness.totalLbRefreshes() - lb_refreshes_before) /
      static_cast<double>(pushes);
}

BENCHMARK(BM_SotwFullPushUnchanged)
    ->Args({500, 0, 0, 0, 1}) // RoundRobin,     default val, baseline,        wrapped
    ->Args({500, 0, 0, 1, 1}) // RoundRobin,     default val, reuse_unchanged, wrapped
    ->Args({500, 0, 0, 2, 1}) // RoundRobin,     default val, skip_unchanged,  wrapped
    ->Args({500, 0, 0, 0, 0}) // RoundRobin,     default val, baseline,        unwrapped
    ->Args({500, 0, 0, 1, 0}) // RoundRobin,     default val, reuse_unchanged, unwrapped
    ->Args({500, 0, 0, 2, 0}) // RoundRobin,     default val, skip_unchanged,  unwrapped
    ->Args({500, 0, 1, 0, 1}) // RoundRobin,     ignore unk,  baseline,        wrapped
    ->Args({500, 0, 1, 2, 1}) // RoundRobin,     ignore unk,  skip_unchanged,  wrapped
    ->Args({500, 1, 0, 0, 1}) // RingHash(1024), default val, baseline,        wrapped
    ->Args({500, 1, 0, 2, 1}) // RingHash(1024), default val, skip_unchanged,  wrapped
    ->Args({500, 3, 0, 0, 1}) // Maglev(65537),  default val, baseline,        wrapped
    ->Args({500, 3, 0, 2, 1}) // Maglev(65537),  default val, skip_unchanged,  wrapped
    ->Unit(::benchmark::kMillisecond);

// 2. Full push followed by a single-cluster partial push, exercising WatchMap empty-update
//    handling on omitted watches.
//    Each iteration sends 1 full push + 1 single-cluster partial push.
static void BM_SotwFullPlusPartialAmplification(State& state) {
  Thread::MutexBasicLockable lock;
  Logger::Context logging_state(spdlog::level::warn, Logger::Logger::DEFAULT_LOG_FORMAT, lock,
                                false);
  const size_t num_clusters = skipExpensiveBenchmarks() ? 2 : state.range(0);
  const LbMode lb_mode = static_cast<LbMode>(state.range(1));
  constexpr size_t kEndpointsPerCluster = 18;

  MultiClusterEdsHarness harness(num_clusters, kEndpointsPerCluster, /*use_delta_mux=*/false,
                                 lb_mode, /*ignore_unknown_dynamic_fields=*/false,
                                 /*wrap_in_resource=*/true);

  uint64_t version = 1;
  uint32_t weight_bump = 1;
  harness.pushSotw(harness.buildSotwFullResponse(version++));

  const uint64_t success_before = harness.totalUpdateSuccess();
  const uint64_t empty_before = harness.totalUpdateEmpty();
  uint64_t cycles = 0;

  for (auto _ : state) {
    state.PauseTiming();
    auto full_resp = harness.buildSotwFullResponse(version++);
    auto partial_resp = harness.buildSotwPartialSingleClusterResponse(cycles % num_clusters,
                                                                      version++, weight_bump++);
    state.ResumeTiming();
    harness.pushSotw(std::move(full_resp));
    harness.pushSotw(std::move(partial_resp));
    ++cycles;
  }

  state.counters["update_success_per_cycle"] =
      static_cast<double>(harness.totalUpdateSuccess() - success_before) /
      static_cast<double>(cycles);
  state.counters["update_empty_per_cycle"] =
      static_cast<double>(harness.totalUpdateEmpty() - empty_before) / static_cast<double>(cycles);
}

BENCHMARK(BM_SotwFullPlusPartialAmplification)
    ->Args({500, 0})
    ->Args({500, 1})
    ->Unit(::benchmark::kMillisecond);

// 3. Steady-state SOTW partial push (simulates a control plane sending partial updates without
//    periodic full snapshots): after initial full push + 1 partial push transitions unchanged
//    watches to state_of_the_world_empty_=true, measures 1-cluster partial SOTW updates.
static void BM_SotwSteadyPartialSingleCluster(State& state) {
  Thread::MutexBasicLockable lock;
  Logger::Context logging_state(spdlog::level::warn, Logger::Logger::DEFAULT_LOG_FORMAT, lock,
                                false);
  const size_t num_clusters = skipExpensiveBenchmarks() ? 2 : state.range(0);
  const LbMode lb_mode = static_cast<LbMode>(state.range(1));
  constexpr size_t kEndpointsPerCluster = 18;

  MultiClusterEdsHarness harness(num_clusters, kEndpointsPerCluster, /*use_delta_mux=*/false,
                                 lb_mode, /*ignore_unknown_dynamic_fields=*/false,
                                 /*wrap_in_resource=*/true);

  uint64_t version = 1;
  uint32_t weight_bump = 1;
  harness.pushSotw(harness.buildSotwFullResponse(version++));
  // Transition all non-changing watches to state_of_the_world_empty_=true.
  harness.pushSotw(harness.buildSotwPartialSingleClusterResponse(0, version++, weight_bump++));

  const uint64_t success_before = harness.totalUpdateSuccess();
  const uint64_t empty_before = harness.totalUpdateEmpty();
  uint64_t pushes = 0;

  for (auto _ : state) {
    state.PauseTiming();
    auto partial_resp = harness.buildSotwPartialSingleClusterResponse(pushes % num_clusters,
                                                                      version++, weight_bump++);
    state.ResumeTiming();
    harness.pushSotw(std::move(partial_resp));
    ++pushes;
  }

  state.counters["update_success_per_push"] =
      static_cast<double>(harness.totalUpdateSuccess() - success_before) /
      static_cast<double>(pushes);
  state.counters["update_empty_per_push"] =
      static_cast<double>(harness.totalUpdateEmpty() - empty_before) / static_cast<double>(pushes);
}

BENCHMARK(BM_SotwSteadyPartialSingleCluster)
    ->Args({500, 0})
    ->Args({500, 1})
    ->Unit(::benchmark::kMillisecond);

// 4. Incremental Delta EDS push (GrpcMuxDelta) for 1 changed cluster across K
//    subscribed clusters.
static void BM_DeltaSingleClusterPush(State& state) {
  Thread::MutexBasicLockable lock;
  Logger::Context logging_state(spdlog::level::warn, Logger::Logger::DEFAULT_LOG_FORMAT, lock,
                                false);
  const size_t num_clusters = skipExpensiveBenchmarks() ? 2 : state.range(0);
  const LbMode lb_mode = static_cast<LbMode>(state.range(1));
  constexpr size_t kEndpointsPerCluster = 18;

  MultiClusterEdsHarness harness(num_clusters, kEndpointsPerCluster, /*use_delta_mux=*/true,
                                 lb_mode, /*ignore_unknown_dynamic_fields=*/false,
                                 /*wrap_in_resource=*/true);

  uint64_t version = 1;
  uint32_t weight_bump = 1;
  harness.pushDelta(harness.buildDeltaFullResponse(version++));
  RELEASE_ASSERT(harness.totalHosts() == num_clusters * kEndpointsPerCluster,
                 "unexpected host count");

  const uint64_t success_before = harness.totalUpdateSuccess();
  const uint64_t empty_before = harness.totalUpdateEmpty();
  uint64_t pushes = 0;

  for (auto _ : state) {
    state.PauseTiming();
    auto delta_resp =
        harness.buildDeltaSingleClusterResponse(pushes % num_clusters, version++, weight_bump++);
    state.ResumeTiming();
    harness.pushDelta(std::move(delta_resp));
    ++pushes;
  }

  state.counters["update_success_per_push"] =
      static_cast<double>(harness.totalUpdateSuccess() - success_before) /
      static_cast<double>(pushes);
  state.counters["update_empty_per_push"] =
      static_cast<double>(harness.totalUpdateEmpty() - empty_before) / static_cast<double>(pushes);
}

BENCHMARK(BM_DeltaSingleClusterPush)
    ->Args({500, 0})
    ->Args({500, 1})
    ->Unit(::benchmark::kMillisecond);

// 5. SOTW CDS unchanged-cluster decode + serializeDeterministically hash cost
//    (models high-cluster-count SOTW CDS churn where all clusters are resent).
//    Args: {num_clusters, ignore_unknown_dynamic_fields}
static void BM_SotwCdsUnchangedDecodeAndHash(State& state) {
  Thread::MutexBasicLockable lock;
  Logger::Context logging_state(spdlog::level::warn, Logger::Logger::DEFAULT_LOG_FORMAT, lock,
                                false);
  const size_t num_clusters = skipExpensiveBenchmarks() ? 2 : state.range(0);
  const bool ignore_unknown_dynamic_fields = state.range(1) != 0;

  ProtobufMessage::NullValidationVisitorImpl null_visitor;
  ProtobufMessage::WarningValidationVisitorImpl warning_visitor;
  ProtobufMessage::ValidationVisitor& visitor =
      ignore_unknown_dynamic_fields
          ? static_cast<ProtobufMessage::ValidationVisitor&>(null_visitor)
          : static_cast<ProtobufMessage::ValidationVisitor&>(warning_visitor);

  Config::OpaqueResourceDecoderImpl<envoy::config::cluster::v3::Cluster> decoder(visitor, "name");

  // Build realistic Cluster protos (EDS + metadata maps + LB config).
  envoy::service::discovery::v3::DiscoveryResponse response;
  response.set_type_url(std::string(kClusterTypeUrl));
  response.set_version_info("v-1");
  for (size_t i = 0; i < num_clusters; ++i) {
    envoy::config::cluster::v3::Cluster c;
    c.set_name(absl::StrCat("backend-service-", i));
    c.set_type(envoy::config::cluster::v3::Cluster::EDS);
    c.mutable_connect_timeout()->set_seconds(30);
    c.set_lb_policy(envoy::config::cluster::v3::Cluster::RING_HASH);
    c.mutable_eds_cluster_config()->set_service_name(c.name());
    c.mutable_eds_cluster_config()->mutable_eds_config()->mutable_ads();
    c.mutable_eds_cluster_config()->mutable_eds_config()->set_resource_api_version(
        envoy::config::core::v3::V3);
    Config::Metadata::mutableMetadataValue(*c.mutable_metadata(), "envoy.lb", "tenant")
        .set_string_value("tenant-1");
    Config::Metadata::mutableMetadataValue(*c.mutable_metadata(), "envoy.lb", "service")
        .set_string_value(c.name());
    Config::Metadata::mutableMetadataValue(*c.mutable_metadata(), "envoy.lb", "region")
        .set_string_value("us-east5");
    auto wrapped = makeWrappedResource(c.name(), "v-1", c, i + 1);
    std::ignore = response.add_resources()->PackFrom(wrapped);
  }

  for (auto _ : state) {
    Protobuf::Arena arena(decoder.arenaOptions());
    uint64_t hash_acc = 0;
    for (const auto& any : response.resources()) {
      auto decoded = *Config::DecodedResourceImpl::fromResource(decoder, any, "v-1", arena);
      hash_acc ^= HashUtil::xxHash64(MessageUtil::serializeDeterministically(decoded->resource()));
    }
    ::benchmark::DoNotOptimize(hash_acc);
  }
}

BENCHMARK(BM_SotwCdsUnchangedDecodeAndHash)
    ->Args({500, 0})
    ->Args({500, 1})
    ->Unit(::benchmark::kMillisecond);

// 5b. Full SOTW CDS push through GrpcMuxSotw + SotwSubscriptionState + WatchMap
//     (499 unchanged clusters + 1 mutated cluster, wrapped or unwrapped).
//     Compares baseline, reuse_unchanged_resources, and sotw_skip_unchanged_resources.
//     Args: {num_clusters, ignore_unknown_dynamic_fields,
//            opt_mode (0=Baseline,1=ReuseUnchanged,2=SkipUnchanged),
//            wrap_in_resource (0=unwrapped,1=wrapped)}
static void BM_SotwCdsMuxOneClusterChanged(State& state) {
  Thread::MutexBasicLockable lock;
  Logger::Context logging_state(spdlog::level::warn, Logger::Logger::DEFAULT_LOG_FORMAT, lock,
                                false);
  const size_t num_clusters = skipExpensiveBenchmarks() ? 2 : state.range(0);
  const bool ignore_unknown_dynamic_fields = state.range(1) != 0;
  const SotwOptMode opt_mode = static_cast<SotwOptMode>(state.range(2));
  const bool wrap_in_resource = state.range(3) != 0;

  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.sotw_skip_unchanged_resources",
                               opt_mode == SotwOptMode::kSkipUnchanged ? "true" : "false"}});

  NiceMock<Server::Configuration::MockServerFactoryContext> server_context;
  Stats::Scope& scope = *server_context.store_.rootScope();
  ProtobufMessage::NullValidationVisitorImpl null_visitor;
  ProtobufMessage::WarningValidationVisitorImpl warning_visitor;
  ProtobufMessage::ValidationVisitor& visitor =
      ignore_unknown_dynamic_fields
          ? static_cast<ProtobufMessage::ValidationVisitor&>(null_visitor)
          : static_cast<ProtobufMessage::ValidationVisitor&>(warning_visitor);
  auto decoder =
      std::make_shared<Config::OpaqueResourceDecoderImpl<envoy::config::cluster::v3::Cluster>>(
          visitor, "name");
  NiceMock<Random::MockRandomGenerator> random;
  NiceMock<LocalInfo::MockLocalInfo> local_info;
  auto* async_client = new NiceMock<Grpc::MockAsyncClient>();
  NiceMock<Grpc::MockAsyncStream> async_stream;
  ON_CALL(*async_client, startRaw(_, _, _, _)).WillByDefault(Return(&async_stream));
  auto backoff = std::make_unique<JitteredExponentialBackOffStrategy>(
      Config::SubscriptionFactory::RetryInitialDelayMs,
      Config::SubscriptionFactory::RetryMaxDelayMs, random);
  Config::GrpcMuxContext ctx{
      /*async_client_=*/std::unique_ptr<Grpc::MockAsyncClient>(async_client),
      /*failover_async_client_=*/nullptr,
      /*dispatcher_=*/server_context.dispatcher_,
      /*service_method_=*/
      *Protobuf::DescriptorPool::generated_pool()->FindMethodByName(
          "envoy.service.discovery.v3.AggregatedDiscoveryService.StreamAggregatedResources"),
      /*local_info_=*/local_info,
      /*rate_limit_settings_=*/{},
      /*scope_=*/scope,
      /*config_validators_=*/std::make_unique<NiceMock<Config::MockCustomConfigValidators>>(),
      /*xds_resources_delegate_=*/Config::XdsResourcesDelegateOptRef(),
      /*xds_config_tracker_=*/Config::XdsConfigTrackerOptRef(),
      /*backoff_strategy_=*/std::move(backoff),
      /*target_xds_authority_=*/"",
      /*eds_resources_cache_=*/nullptr,
      /*skip_subsequent_node_=*/true,
      /*load_stats_reporter_factory_=*/nullptr,
      /*reuse_unchanged_resources_=*/opt_mode == SotwOptMode::kReuseUnchanged};
  auto mux = std::make_shared<Config::XdsMux::GrpcMuxSotw>(ctx);

  // Minimal CDS-style callback matching CdsApiHelper + ClusterManagerImpl::addOrUpdateCluster
  // serialized_config_hash_ check for decoded clusters, skipping when isUnchanged() is true.
  class CdsHashCallbacks : public Config::SubscriptionCallbacks {
  public:
    absl::Status onConfigUpdate(const std::vector<Config::DecodedResourceRef>& resources,
                                const std::string&) override {
      for (const auto& r : resources) {
        if (r.get().isUnchanged()) {
          ++skipped_unchanged_;
          continue;
        }
        ++decoded_and_hashed_;
        hash_acc_ ^=
            HashUtil::xxHash64(MessageUtil::serializeDeterministically(r.get().resource()));
      }
      return absl::OkStatus();
    }
    absl::Status onConfigUpdate(const std::vector<Config::DecodedResourceRef>&,
                                const Protobuf::RepeatedPtrField<std::string>&,
                                const std::string&) override {
      return absl::OkStatus();
    }
    void onConfigUpdateFailed(Config::ConfigUpdateFailureReason, const EnvoyException*) override {}
    bool supportsUnchangedResources() const override { return true; }
    uint64_t skipped_unchanged_{0};
    uint64_t decoded_and_hashed_{0};
    uint64_t hash_acc_{0};
  };

  CdsHashCallbacks cds_callbacks;
  Config::SubscriptionStats sub_stats = Config::Utility::generateStats(scope);
  Config::GrpcSubscriptionImpl sub(mux, cds_callbacks, decoder, sub_stats,
                                   std::string(kClusterTypeUrl), server_context.dispatcher_,
                                   std::chrono::milliseconds(0), false,
                                   Config::SubscriptionOptions());
  sub.start({});

  std::vector<envoy::config::cluster::v3::Cluster> clusters;
  std::vector<Protobuf::Any> packed_clusters;
  clusters.reserve(num_clusters);
  packed_clusters.reserve(num_clusters);
  for (size_t i = 0; i < num_clusters; ++i) {
    envoy::config::cluster::v3::Cluster c;
    c.set_name(absl::StrCat("backend-service-", i));
    c.set_type(envoy::config::cluster::v3::Cluster::EDS);
    c.mutable_connect_timeout()->set_seconds(30);
    c.set_lb_policy(envoy::config::cluster::v3::Cluster::RING_HASH);
    c.mutable_eds_cluster_config()->set_service_name(c.name());
    c.mutable_eds_cluster_config()->mutable_eds_config()->mutable_ads();
    c.mutable_eds_cluster_config()->mutable_eds_config()->set_resource_api_version(
        envoy::config::core::v3::V3);
    Config::Metadata::mutableMetadataValue(*c.mutable_metadata(), "envoy.lb", "tenant")
        .set_string_value("tenant-1");
    Config::Metadata::mutableMetadataValue(*c.mutable_metadata(), "envoy.lb", "service")
        .set_string_value(c.name());
    Config::Metadata::mutableMetadataValue(*c.mutable_metadata(), "envoy.lb", "region")
        .set_string_value("us-east5");
    Protobuf::Any packed;
    packed.set_type_url(std::string(kClusterTypeUrl));
    packed.set_value(MessageUtil::serializeDeterministically(c));
    packed_clusters.push_back(std::move(packed));
    clusters.push_back(std::move(c));
  }

  auto build_cds = [&](uint64_t version_num, size_t mutated_idx) {
    auto resp = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    resp->set_type_url(std::string(kClusterTypeUrl));
    const std::string ver = absl::StrCat("v-", version_num);
    resp->set_version_info(ver);
    resp->set_nonce(absl::StrCat("n-", version_num));
    for (size_t i = 0; i < num_clusters; ++i) {
      if (i == mutated_idx) {
        envoy::config::cluster::v3::Cluster c = clusters[i];
        c.mutable_connect_timeout()->set_seconds(30 + (version_num % 100));
        Protobuf::Any packed;
        packed.set_type_url(std::string(kClusterTypeUrl));
        packed.set_value(MessageUtil::serializeDeterministically(c));
        if (wrap_in_resource) {
          auto wrapped = makeWrappedAnyResource(c.name(), ver, packed, version_num);
          std::ignore = resp->add_resources()->PackFrom(wrapped);
        } else {
          resp->add_resources()->CopyFrom(packed);
        }
      } else if (wrap_in_resource) {
        auto wrapped =
            makeWrappedAnyResource(clusters[i].name(), ver, packed_clusters[i], version_num);
        std::ignore = resp->add_resources()->PackFrom(wrapped);
      } else {
        resp->add_resources()->CopyFrom(packed_clusters[i]);
      }
    }
    return resp;
  };

  uint64_t ver = 1;
  mux->grpcStreamForTest().onReceiveMessage(build_cds(ver++, num_clusters)); // Seed all clusters.
  const uint64_t skipped_before = cds_callbacks.skipped_unchanged_;
  const uint64_t decoded_before = cds_callbacks.decoded_and_hashed_;
  uint64_t pushes = 0;

  for (auto _ : state) {
    state.PauseTiming();
    auto resp = build_cds(ver++, 0); // Mutate cluster 0 on each push; 499 unchanged.
    state.ResumeTiming();
    mux->grpcStreamForTest().onReceiveMessage(std::move(resp));
    ++pushes;
  }

  ::benchmark::DoNotOptimize(cds_callbacks.hash_acc_);
  state.counters["skipped_per_push"] =
      static_cast<double>(cds_callbacks.skipped_unchanged_ - skipped_before) /
      static_cast<double>(pushes);
  state.counters["decoded_per_push"] =
      static_cast<double>(cds_callbacks.decoded_and_hashed_ - decoded_before) /
      static_cast<double>(pushes);
}

BENCHMARK(BM_SotwCdsMuxOneClusterChanged)
    ->Args({500, 0, 0, 1}) // default val, baseline,        wrapped
    ->Args({500, 0, 1, 1}) // default val, reuse_unchanged, wrapped
    ->Args({500, 0, 2, 1}) // default val, skip_unchanged,  wrapped
    ->Args({500, 0, 0, 0}) // default val, baseline,        unwrapped
    ->Args({500, 0, 1, 0}) // default val, reuse_unchanged, unwrapped
    ->Args({500, 0, 2, 0}) // default val, skip_unchanged,  unwrapped
    ->Args({500, 1, 0, 1}) // ignore unk,  baseline,        wrapped
    ->Args({500, 1, 2, 1}) // ignore unk,  skip_unchanged,  wrapped
    ->Unit(::benchmark::kMillisecond);

// 6. SOTW RDS unchanged-RouteConfiguration decode + serializeDeterministically.
//    Args: {num_routes, ignore_unknown_dynamic_fields}
static void BM_SotwRdsUnchangedDecodeAndHash(State& state) {
  Thread::MutexBasicLockable lock;
  Logger::Context logging_state(spdlog::level::warn, Logger::Logger::DEFAULT_LOG_FORMAT, lock,
                                false);
  const size_t num_routes = skipExpensiveBenchmarks() ? 2 : state.range(0);
  const bool ignore_unknown_dynamic_fields = state.range(1) != 0;

  ProtobufMessage::NullValidationVisitorImpl null_visitor;
  ProtobufMessage::WarningValidationVisitorImpl warning_visitor;
  ProtobufMessage::ValidationVisitor& visitor =
      ignore_unknown_dynamic_fields
          ? static_cast<ProtobufMessage::ValidationVisitor&>(null_visitor)
          : static_cast<ProtobufMessage::ValidationVisitor&>(warning_visitor);

  Config::OpaqueResourceDecoderImpl<envoy::config::route::v3::RouteConfiguration> decoder(visitor,
                                                                                          "name");

  envoy::config::route::v3::RouteConfiguration rc;
  rc.set_name("bench-url-map");
  auto* vh = rc.add_virtual_hosts();
  vh->set_name("vh-0");
  vh->add_domains("*");
  for (size_t i = 0; i < num_routes; ++i) {
    auto* route = vh->add_routes();
    route->mutable_match()->set_prefix(absl::StrCat("/v1/models/model-", i, "/"));
    route->mutable_route()->set_cluster(absl::StrCat("backend-service-", i));
    Protobuf::Struct filter_cfg;
    (*filter_cfg.mutable_fields())["route_id"].set_string_value(absl::StrCat("r-", i));
    std::ignore =
        (*route->mutable_typed_per_filter_config())["envoy.filters.http.ext_proc"].PackFrom(
            filter_cfg);
  }
  envoy::service::discovery::v3::DiscoveryResponse response;
  response.set_type_url(std::string(kRouteTypeUrl));
  response.set_version_info("v-1");
  auto wrapped = makeWrappedResource(rc.name(), "v-1", rc, 1);
  std::ignore = response.add_resources()->PackFrom(wrapped);

  for (auto _ : state) {
    Protobuf::Arena arena(decoder.arenaOptions());
    auto decoded =
        *Config::DecodedResourceImpl::fromResource(decoder, response.resources(0), "v-1", arena);
    uint64_t h = HashUtil::xxHash64(MessageUtil::serializeDeterministically(decoded->resource()));
    ::benchmark::DoNotOptimize(h);
  }
}

BENCHMARK(BM_SotwRdsUnchangedDecodeAndHash)
    ->Args({1000, 0})
    ->Args({1000, 1})
    ->Unit(::benchmark::kMillisecond);

} // namespace
} // namespace Upstream
} // namespace Envoy
