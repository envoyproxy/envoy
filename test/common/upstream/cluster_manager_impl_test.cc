#include "envoy/admin/v3/config_dump.pb.h"
#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/cluster/v3/cluster.pb.validate.h"
#include "envoy/config/config_validator.h"
#include "envoy/config/core/v3/base.pb.h"

#include "source/common/config/null_grpc_mux_impl.h"
#include "source/common/config/resource_name.h"
#include "source/common/config/xds_resource.h"
#include "source/common/http/message_impl.h"
#include "source/common/network/raw_buffer_socket.h"
#include "source/common/network/resolver_impl.h"
#include "source/common/router/context_impl.h"
#include "source/extensions/transport_sockets/raw_buffer/config.h"

#include "test/common/quic/test_utils.h"
#include "test/common/upstream/cluster_manager_impl_test_common.h"
#include "test/common/upstream/test_cluster_manager.h"
#include "test/common/upstream/utility.h"
#include "test/config/v2_link_hacks.h"
#include "test/mocks/config/mocks.h"
#include "test/mocks/http/conn_pool.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/matcher/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/server/instance.h"
#include "test/mocks/upstream/cluster_priority_set.h"
#include "test/mocks/upstream/cluster_update_callbacks.h"
#include "test/mocks/upstream/cluster_update_callbacks_handle.h"
#include "test/mocks/upstream/load_balancer_context.h"
#include "test/mocks/upstream/thread_aware_load_balancer.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

namespace Envoy {
namespace Upstream {

namespace {

using ::envoy::config::bootstrap::v3::Bootstrap;
using ::Envoy::StatusHelpers::StatusCodeIs;
using ::testing::_;
using ::testing::DoAll;
using ::testing::HasSubstr;
using ::testing::InSequence;
using ::testing::Mock;
using ::testing::NiceMock;
using ::testing::Return;
using ::testing::ReturnNew;
using ::testing::ReturnRef;
using ::testing::SaveArg;

using namespace std::chrono_literals;

void verifyCaresDnsConfigAndUnpack(
    const envoy::config::core::v3::TypedExtensionConfig& typed_dns_resolver_config,
    envoy::extensions::network::dns_resolver::cares::v3::CaresDnsResolverConfig& cares) {
  // Verify typed DNS resolver config is c-ares.
  EXPECT_EQ(typed_dns_resolver_config.name(), std::string(Network::CaresDnsResolver));
  EXPECT_EQ(
      typed_dns_resolver_config.typed_config().type_url(),
      "type.googleapis.com/envoy.extensions.network.dns_resolver.cares.v3.CaresDnsResolverConfig");
  std::ignore = typed_dns_resolver_config.typed_config().UnpackTo(&cares);
}

class AlpnSocketFactory : public Network::RawBufferSocketFactory {
public:
  bool supportsAlpn() const override { return true; }
};

class AlpnTestConfigFactory
    : public Envoy::Extensions::TransportSockets::RawBuffer::UpstreamRawBufferSocketFactory {
public:
  std::string name() const override { return "envoy.transport_sockets.alpn"; }
  absl::StatusOr<Network::UpstreamTransportSocketFactoryPtr>
  createTransportSocketFactory(const Protobuf::Message&,
                               Server::Configuration::TransportSocketFactoryContext&) override {
    return std::make_unique<AlpnSocketFactory>();
  }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }
};

TEST_F(ClusterManagerImplTest, MultipleProtocolClusterAlpn) {
  AlpnTestConfigFactory alpn_factory;
  Registry::InjectFactory<Server::Configuration::UpstreamTransportSocketConfigFactory>
      registered_factory(alpn_factory);

  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: http12_cluster
      connect_timeout: 0.250s
      lb_policy: ROUND_ROBIN
      typed_extension_protocol_options:
        envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
          "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
          auto_config:
            http2_protocol_options: {}
            http_protocol_options: {}
      transport_socket:
        name: envoy.transport_sockets.alpn
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
  )EOF";
  create(parseBootstrapFromV3Yaml(yaml));
}

TEST_F(ClusterManagerImplTest, MultipleHealthCheckSuccess) {
  const std::string yaml = R"EOF(
 static_resources:
  clusters:
  - name: service_google
    connect_timeout: 0.25s
    health_checks:
      - timeout: 1s
        interval: 1s
        unhealthy_threshold: 1
        healthy_threshold: 1
        name: first
        http_health_check:
          path: "/blah"
      - timeout: 1s
        interval: 1s
        unhealthy_threshold: 1
        healthy_threshold: 1
        name: second
        http_health_check:
          path: "/"
  )EOF";

  create(parseBootstrapFromV3Yaml(yaml));
}

TEST_F(ClusterManagerImplTest, MultipleHealthCheckMissingName) {
  const std::string yaml = R"EOF(
 static_resources:
  clusters:
  - name: service_google
    connect_timeout: 0.25s
    health_checks:
      - timeout: 1s
        interval: 1s
        name: this one has a name but the other does not
        unhealthy_threshold: 1
        healthy_threshold: 1
        http_health_check:
          path: "/blah"
      - timeout: 1s
        interval: 1s
        unhealthy_threshold: 1
        healthy_threshold: 1
        http_health_check:
          path: "/"
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(create(parseBootstrapFromV3Yaml(yaml)), EnvoyException,
                            "health check at index 1 is missing a name; all health checks "
                            "must have a name when multiple health checks are configured");
}

TEST_F(ClusterManagerImplTest, MultipleProtocolCluster) {
  time_system_.setSystemTime(std::chrono::milliseconds(1234567891234));

  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: http12_cluster
      connect_timeout: 0.250s
      lb_policy: ROUND_ROBIN
      http2_protocol_options: {}
      http_protocol_options: {}
      protocol_selection: USE_DOWNSTREAM_PROTOCOL
  )EOF";
  create(parseBootstrapFromV3Yaml(yaml));
  auto info =
      cluster_manager_->clusters().active_clusters_.find("http12_cluster")->second.get().info();
  EXPECT_NE(0, info->features() & Upstream::ClusterInfo::Features::USE_DOWNSTREAM_PROTOCOL);

  checkConfigDump(R"EOF(
static_clusters:
  - cluster:
      "@type": type.googleapis.com/envoy.config.cluster.v3.Cluster
      name: http12_cluster
      connect_timeout: 0.250s
      lb_policy: ROUND_ROBIN
      http2_protocol_options: {}
      http_protocol_options: {}
      protocol_selection: USE_DOWNSTREAM_PROTOCOL
    last_updated:
      seconds: 1234567891
      nanos: 234000000
dynamic_active_clusters:
dynamic_warming_clusters:
)EOF");

  Matchers::MockStringMatcher mock_matcher;
  EXPECT_CALL(mock_matcher, match("http12_cluster")).WillOnce(Return(false));
  checkConfigDump(R"EOF(
static_clusters:
dynamic_active_clusters:
dynamic_warming_clusters:
)EOF",
                  mock_matcher);
}

TEST_F(ClusterManagerImplTest, OutlierEventLog) {
  const std::string json = R"EOF(
  {
    "cluster_manager": {
      "outlier_detection": {
        "event_log_path": "foo"
      }
    },
    "static_resources": {
      "clusters": []
    }
  }
  )EOF";

  EXPECT_CALL(
      factory_.server_context_.access_log_manager_,
      createAccessLog(Filesystem::FilePathAndType{Filesystem::DestinationType::File, "foo"}));
  create(parseBootstrapFromV3Json(json));
}

TEST_F(ClusterManagerImplTest, AdsCluster) {
  // Replace the adsMux to have mocked GrpcMux object that later expectations
  // can be set on.
  std::shared_ptr<NiceMock<Config::MockGrpcMux>> ads_mux =
      std::make_shared<NiceMock<Config::MockGrpcMux>>();
  ON_CALL(factory_.server_context_.xds_manager_, adsMux()).WillByDefault(Return(ads_mux));

  const std::string yaml = R"EOF(
  dynamic_resources:
    ads_config:
      api_type: GRPC
      set_node_on_first_message_only: true
      grpc_services:
        envoy_grpc:
          cluster_name: ads_cluster
  static_resources:
    clusters:
    - name: ads_cluster
      connect_timeout: 0.250s
      type: static
      lb_policy: round_robin
      load_assignment:
        cluster_name: ads_cluster
        endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11001
  )EOF";

  EXPECT_CALL(*ads_mux, start());
  create(parseBootstrapFromV3Yaml(yaml));
}

TEST_F(ClusterManagerImplTest, AdsClusterStartsMuxOnlyOnce) {
  // Replace the adsMux to have mocked GrpcMux object that later expectations
  // can be set on.
  std::shared_ptr<NiceMock<Config::MockGrpcMux>> ads_mux =
      std::make_shared<NiceMock<Config::MockGrpcMux>>();
  ON_CALL(factory_.server_context_.xds_manager_, adsMux()).WillByDefault(Return(ads_mux));

  const std::string yaml = R"EOF(
  dynamic_resources:
    ads_config:
      api_type: GRPC
      set_node_on_first_message_only: true
      grpc_services:
        envoy_grpc:
          cluster_name: ads_cluster
  static_resources:
    clusters:
    - name: ads_cluster
      connect_timeout: 0.250s
      type: static
      lb_policy: round_robin
      load_assignment:
        cluster_name: ads_cluster
        endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11001
  )EOF";

  EXPECT_CALL(*ads_mux, start());
  create(parseBootstrapFromV3Yaml(yaml));

  const std::string update_static_ads_cluster_yaml = R"EOF(
    name: ads_cluster
    connect_timeout: 0.250s
    type: static
    lb_policy: round_robin
    load_assignment:
      cluster_name: ads_cluster
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 12001
  )EOF";

  // The static ads_cluster should not be updated by the ClusterManager (only dynamic clusters can
  // be added or updated outside of the Bootstrap config).
  EXPECT_FALSE(*cluster_manager_->addOrUpdateCluster(
      parseClusterFromV3Yaml(update_static_ads_cluster_yaml), "version2"));
  EXPECT_EQ(0, factory_.stats_.counter("cluster_manager.cluster_updated").value());
  EXPECT_EQ(1, factory_.stats_
                   .gauge("cluster_manager.active_clusters", Stats::Gauge::ImportMode::NeverImport)
                   .value());
  EXPECT_EQ(0, factory_.stats_.counter("cluster_manager.cluster_modified").value());

  const std::string new_cluster_yaml = R"EOF(
    name: new_cluster
    connect_timeout: 0.250s
    type: static
    lb_policy: round_robin
    load_assignment:
      cluster_name: new_cluster
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 12001
  )EOF";

  EXPECT_TRUE(
      *cluster_manager_->addOrUpdateCluster(parseClusterFromV3Yaml(new_cluster_yaml), "version1"));
  EXPECT_EQ(0, factory_.stats_.counter("cluster_manager.cluster_updated").value());
  EXPECT_EQ(2, factory_.stats_
                   .gauge("cluster_manager.active_clusters", Stats::Gauge::ImportMode::NeverImport)
                   .value());
  EXPECT_EQ(0, factory_.stats_.counter("cluster_manager.cluster_modified").value());
}

// A CDS update that adds one transport socket match keeps the factories of unchanged matches.
TEST_F(ClusterManagerImplTest, ClusterUpdateReusesUnchangedTransportSocketFactories) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.reuse_unchanged_transport_socket_factories", "true"}});
  create(defaultConfig());

  const std::string cluster_yaml = R"EOF(
    name: cluster_1
    connect_timeout: 0.250s
    type: static
    lb_policy: round_robin
    transport_socket_matches:
{}
    load_assignment:
      cluster_name: cluster_1
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11001
  )EOF";
  const std::string match_yaml = R"EOF(
    - name: "{0}"
      match:
        pod: "{0}"
      transport_socket:
        name: envoy.transport_sockets.raw_buffer
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.transport_sockets.raw_buffer.v3.RawBuffer
)EOF";
  auto resolve = [this](const std::string& pod) {
    envoy::config::core::v3::Metadata metadata;
    TestUtility::loadFromYaml(
        fmt::format("filter_metadata: {{ envoy.transport_socket_match: {{ pod: \"{}\" }} }}", pod),
        metadata);
    return &cluster_manager_->clusters()
                .active_clusters_.find("cluster_1")
                ->second.get()
                .info()
                ->transportSocketMatcher()
                .resolve(&metadata, nullptr)
                .factory_;
  };

  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(
      parseClusterFromV3Yaml(
          fmt::format(fmt::runtime(cluster_yaml), fmt::format(fmt::runtime(match_yaml), "a"))),
      "v1"));
  const auto* factory_a = resolve("a");

  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(
      parseClusterFromV3Yaml(
          fmt::format(fmt::runtime(cluster_yaml), fmt::format(fmt::runtime(match_yaml), "a") +
                                                      fmt::format(fmt::runtime(match_yaml), "b"))),
      "v2"));
  EXPECT_EQ(1, factory_.stats_.counter("cluster_manager.cluster_modified").value());
  EXPECT_EQ(factory_a, resolve("a"));
  EXPECT_NE(factory_a, resolve("b"));

  // An endpoint change keeps the match factories.
  envoy::config::cluster::v3::Cluster v3 = parseClusterFromV3Yaml(
      fmt::format(fmt::runtime(cluster_yaml), fmt::format(fmt::runtime(match_yaml), "a") +
                                                  fmt::format(fmt::runtime(match_yaml), "b")));
  v3.mutable_load_assignment()
      ->mutable_endpoints(0)
      ->mutable_lb_endpoints(0)
      ->mutable_endpoint()
      ->mutable_address()
      ->mutable_socket_address()
      ->set_port_value(11002);
  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(v3, "v3"));
  EXPECT_EQ(factory_a, resolve("a"));

  // Any other change rebuilds them. The previous version is kept alive so its factory's address
  // cannot be reused.
  ClusterInfoConstSharedPtr v3_info =
      cluster_manager_->clusters().active_clusters_.find("cluster_1")->second.get().info();
  envoy::config::cluster::v3::Cluster v4 = v3;
  v4.set_alt_stat_name("renamed");
  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(v4, "v4"));
  EXPECT_NE(factory_a, resolve("a"));
}

TEST_F(ClusterManagerImplTest, NoSdsConfig) {
  const std::string yaml = R"EOF(
static_resources:
  clusters:
  - name: cluster_1
    connect_timeout: 0.250s
    type: eds
    lb_policy: round_robin
  )EOF";
  EXPECT_THROW_WITH_MESSAGE(create(parseBootstrapFromV3Yaml(yaml)), EnvoyException,
                            "cannot create an EDS cluster without an EDS config");
}

TEST_F(ClusterManagerImplTest, UnknownClusterType) {
  const std::string json = R"EOF(
  {
    "static_resources": {
      "clusters": [
        {
          "name": "cluster_1",
          "connect_timeout": "0.250s",
          "type": "foo",
          "lb_policy": "round_robin"
        }]
      }
    }
  )EOF";

  EXPECT_THROW_WITH_REGEX(create(parseBootstrapFromV3Json(json)), EnvoyException, "foo");
}

TEST_F(ClusterManagerImplTest, LocalClusterNotDefined) {
  const std::string json = fmt::sprintf(
      R"EOF(
  {
    "cluster_manager": {
      "local_cluster_name": "new_cluster",
    },
    "static_resources": {
      %s
    }
  }
  )EOF",
      clustersJson({defaultStaticClusterJson("cluster_1"), defaultStaticClusterJson("cluster_2")}));

  EXPECT_THROW(create(parseBootstrapFromV3Json(json)), EnvoyException);
}

TEST_F(ClusterManagerImplTest, BadClusterManagerConfig) {
  const std::string json = R"EOF(
  {
    "cluster_manager": {
      "outlier_detection": {
        "event_log_path": "foo"
      },
      "fake_property" : "fake_property"
    },
    "static_resources": {
      "clusters": []
    }
  }
  )EOF";

  EXPECT_THROW_WITH_REGEX(create(parseBootstrapFromV3Json(json)), EnvoyException, "fake_property");
}

TEST_F(ClusterManagerImplTest, LocalClusterDefined) {
  const std::string json = fmt::sprintf(
      R"EOF(
  {
    "cluster_manager": {
      "local_cluster_name": "new_cluster",
    },
    "static_resources": {
      %s
    }
  }
  )EOF",
      clustersJson({defaultStaticClusterJson("cluster_1"), defaultStaticClusterJson("cluster_2"),
                    defaultStaticClusterJson("new_cluster")}));

  create(parseBootstrapFromV3Json(json));
  checkStats(3 /*added*/, 0 /*modified*/, 0 /*removed*/, 3 /*active*/, 0 /*warming*/);

  factory_.tls_.shutdownThread();
}

TEST_F(ClusterManagerImplTest, DuplicateCluster) {
  const std::string json = fmt::sprintf(
      "{\"static_resources\":{%s}}",
      clustersJson({defaultStaticClusterJson("cluster_1"), defaultStaticClusterJson("cluster_1")}));
  const auto config = parseBootstrapFromV3Json(json);
  EXPECT_THROW(create(config), EnvoyException);
}

TEST_F(ClusterManagerImplTest, ValidClusterName) {
  const std::string yaml = R"EOF(
static_resources:
  clusters:
  - name: cluster:name
    connect_timeout: 0.250s
    type: static
    lb_policy: round_robin
    load_assignment:
      cluster_name: foo
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11001
  )EOF";

  create(parseBootstrapFromV3Yaml(yaml));
  cluster_manager_->clusters()
      .active_clusters_.find("cluster:name")
      ->second.get()
      .info()
      ->statsScope()
      .counterFromString("foo")
      .inc();
  EXPECT_EQ(1UL, factory_.stats_.counter("cluster.cluster_name.foo").value());
}

// Validate that the primary clusters are derived from the bootstrap and don't
// include EDS.
TEST_F(ClusterManagerImplTest, PrimaryClusters) {
  const std::string yaml = R"EOF(
static_resources:
  clusters:
  - name: static_cluster
    connect_timeout: 0.250s
    type: static
  - name: logical_dns_cluster
    connect_timeout: 0.250s
    type: logical_dns
    load_assignment:
      endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: foo.com
                  port_value: 11001
  - name: strict_dns_cluster
    connect_timeout: 0.250s
    type: strict_dns
    load_assignment:
      endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: foo.com
                  port_value: 11001
  - name: rest_eds_cluster
    connect_timeout: 0.250s
    type: eds
    eds_cluster_config:
      eds_config:
        api_config_source:
          api_type: GRPC
          grpc_services:
            envoy_grpc:
              cluster_name: static_cluster
  )EOF";
  create(parseBootstrapFromV3Yaml(yaml));
  const auto& primary_clusters = cluster_manager_->primaryClusters();
  EXPECT_THAT(primary_clusters, testing::UnorderedElementsAre(
                                    "static_cluster", "strict_dns_cluster", "logical_dns_cluster"));
}

TEST_F(ClusterManagerImplTest, OriginalDstLbRestriction) {
  const std::string yaml = R"EOF(
static_resources:
  clusters:
  - name: cluster_1
    connect_timeout: 0.250s
    type: original_dst
    lb_policy: round_robin
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      create(parseBootstrapFromV3Yaml(yaml)), EnvoyException,
      "cluster: LB policy ROUND_ROBIN is not valid for Cluster type ORIGINAL_DST. Only "
      "'CLUSTER_PROVIDED' is allowed with cluster type 'ORIGINAL_DST'");
}

TEST_F(ClusterManagerImplTest, SubsetLoadBalancerClusterProvidedLbRestriction) {
  const std::string yaml = R"EOF(
 static_resources:
  clusters:
  - name: cluster_1
    connect_timeout: 0.250s
    type: static
    lb_policy: cluster_provided
    lb_subset_config:
      fallback_policy: ANY_ENDPOINT
      subset_selectors:
        - keys: [ "x" ]
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      create(parseBootstrapFromV3Yaml(yaml)), EnvoyException,
      "cluster: LB policy CLUSTER_PROVIDED cannot be combined with lb_subset_config");
}

TEST_F(ClusterManagerImplTest, SubsetLoadBalancerLocalityAware) {
  const std::string yaml = R"EOF(
 static_resources:
  clusters:
  - name: cluster_1
    connect_timeout: 0.250s
    type: STATIC
    lb_policy: ROUND_ROBIN
    lb_subset_config:
      fallback_policy: ANY_ENDPOINT
      subset_selectors:
        - keys: [ "x" ]
      locality_weight_aware: true
    load_assignment:
      cluster_name: cluster_1
      endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 8000
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 8001
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(create(parseBootstrapFromV3Yaml(yaml)), EnvoyException,
                            "Locality weight aware subset LB requires that a "
                            "locality_weighted_lb_config be set in cluster_1");
}

TEST_F(ClusterManagerImplTest, RingHashLoadBalancerInitialization) {
  const std::string yaml = R"EOF(
 static_resources:
  clusters:
  - name: redis_cluster
    lb_policy: RING_HASH
    ring_hash_lb_config:
      minimum_ring_size: 125
    connect_timeout: 0.250s
    type: STATIC
    load_assignment:
      cluster_name: redis_cluster
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 8000
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 8001
  )EOF";
  create(parseBootstrapFromV3Yaml(yaml));
}

TEST_F(ClusterManagerImplTest, RingHashLoadBalancerV2Initialization) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: redis_cluster
      connect_timeout: 0.250s
      lb_policy: RING_HASH
      load_assignment:
        cluster_name: redis_cluster
        endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 8000
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 8001
      dns_lookup_family: V4_ONLY
      ring_hash_lb_config:
        minimum_ring_size: 125
  )EOF";
  create(parseBootstrapFromV3Yaml(yaml));
}

// Verify EDS clusters have EDS config.
TEST_F(ClusterManagerImplTest, EdsClustersRequireEdsConfig) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_0
      type: EDS
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(create(parseBootstrapFromV3Yaml(yaml)), EnvoyException,
                            "cannot create an EDS cluster without an EDS config");
}

// gRPC/OTLP access loggers would recursively log their own async client exports.
TEST_F(ClusterManagerImplTest, AsyncClientUpstreamLogRejectsUnsupportedLogger) {
  Bootstrap bootstrap;
  auto* log = bootstrap.mutable_cluster_manager()->add_async_client_upstream_log();
  log->set_name("grpc");
  log->mutable_typed_config()->set_type_url(
      "type.googleapis.com/envoy.extensions.access_loggers.grpc.v3.HttpGrpcAccessLogConfig");

  EXPECT_THROW_WITH_MESSAGE(
      create(bootstrap), EnvoyException,
      "async_client_upstream_log: unsupported access logger type "
      "'envoy.extensions.access_loggers.grpc.v3.HttpGrpcAccessLogConfig'; only file and "
      "stdout/stderr access loggers are supported");
}

TEST_F(ClusterManagerImplTest, AsyncClientUpstreamLogTypedStructAndShutdown) {
  auto bootstrap = parseBootstrapFromV3Json(fmt::sprintf(
      "{\"static_resources\":{%s}}", clustersJson({defaultStaticClusterJson("cluster_1")})));
  bootstrap.mutable_cluster_manager()->set_local_cluster_name("cluster_1");
  TestUtility::loadFromYaml(R"EOF(
name: envoy.access_loggers.file
typed_config:
  "@type": type.googleapis.com/xds.type.v3.TypedStruct
  type_url: type.googleapis.com/envoy.extensions.access_loggers.file.v3.FileAccessLog
  value:
    path: async_client.log
    log_format:
      text_format_source:
        inline_string: "async client\n"
)EOF",
                            *bootstrap.mutable_cluster_manager()->add_async_client_upstream_log());

  auto& log_manager = factory_.server_context_.access_log_manager_;
  EXPECT_CALL(log_manager, createAccessLog(_)).WillOnce([&](const auto&) {
    EXPECT_EQ(cluster_manager_->clusters().active_clusters_.size(), 1);
    EXPECT_NE(cluster_manager_->getThreadLocalCluster("cluster_1"), nullptr);
    return log_manager.file_;
  });
  create(bootstrap);

  auto* pool = new NiceMock<Http::ConnectionPool::MockInstance>();
  EXPECT_CALL(factory_, allocateConnPool_(_, _, _, _, _, _, _)).WillOnce(Return(pool));
  testing::StrictMock<ConnectionPool::MockCancellable> pending;
  EXPECT_CALL(*pool, newStream(_, _, _)).Times(2).WillRepeatedly(Return(&pending));
  EXPECT_CALL(pending, cancel(_)).Times(2);
  NiceMock<Http::MockAsyncClientCallbacks> callbacks;
  auto& client = cluster_manager_->getThreadLocalCluster("cluster_1")->httpAsyncClient();
  const auto send_request = [&]() {
    return client.send(std::make_unique<Http::RequestMessageImpl>(
                           Http::RequestHeaderMapPtr{new Http::TestRequestHeaderMapImpl{
                               {":method", "GET"}, {":path", "/"}, {":authority", "host"}}}),
                       callbacks, Http::AsyncClient::RequestOptions());
  };

  auto* request = send_request();
  ASSERT_NE(request, nullptr);
  EXPECT_CALL(*log_manager.file_, write("async client\n"));
  request->cancel();
  factory_.tls_.dispatcher_.clearDeferredDeleteList();
  Mock::VerifyAndClearExpectations(log_manager.file_.get());

  ASSERT_NE(send_request(), nullptr);
  EXPECT_CALL(*log_manager.file_, write(_)).Times(0);
  factory_.tls_.shutdownThread();
}

// Verify that specifying a cluster provided LB, but the cluster doesn't provide one is an error.
TEST_F(ClusterManagerImplTest, ClusterProvidedLbNoLb) {
  const std::string json = fmt::sprintf("{\"static_resources\":{%s}}",
                                        clustersJson({defaultStaticClusterJson("cluster_0")}));

  std::shared_ptr<MockClusterMockPrioritySet> cluster1(new NiceMock<MockClusterMockPrioritySet>());
  cluster1->info_->name_ = "cluster_0";

  ON_CALL(*cluster1->info_, loadBalancerFactory())
      .WillByDefault(
          ReturnRef(Config::Utility::getAndCheckFactoryByName<Upstream::TypedLoadBalancerFactory>(
              "envoy.load_balancing_policies.cluster_provided")));

  EXPECT_CALL(factory_, clusterFromProto_(_, _, _))
      .WillOnce(Return(std::make_pair(cluster1, nullptr)));
  EXPECT_THROW_WITH_MESSAGE(create(parseBootstrapFromV3Json(json)), EnvoyException,
                            "cluster manager: cluster provided LB specified but cluster "
                            "'cluster_0' did not provide one. Check cluster documentation.");
}

// Verify that not specifying a cluster provided LB, but the cluster does provide one is an error.
TEST_F(ClusterManagerImplTest, ClusterProvidedLbNotConfigured) {
  const std::string json = fmt::sprintf("{\"static_resources\":{%s}}",
                                        clustersJson({defaultStaticClusterJson("cluster_0")}));

  std::shared_ptr<MockClusterMockPrioritySet> cluster1(new NiceMock<MockClusterMockPrioritySet>());
  cluster1->info_->name_ = "cluster_0";
  EXPECT_CALL(factory_, clusterFromProto_(_, _, _))
      .WillOnce(Return(std::make_pair(cluster1, new MockThreadAwareLoadBalancer())));
  EXPECT_THROW_WITH_MESSAGE(create(parseBootstrapFromV3Json(json)), EnvoyException,
                            "cluster manager: cluster provided LB not specified but cluster "
                            "'cluster_0' provided one. Check cluster documentation.");
}

// Verify that multiple load balancing policies can be specified, and Envoy selects the first
// policy that it has a factory for.
TEST_F(ClusterManagerImplTest, LbPolicyConfig) {
  // envoy.load_balancers.custom_lb is registered by linking in
  // //test/integration/load_balancers:custom_lb_policy.
  const std::string yaml = fmt::format(R"EOF(
 static_resources:
  clusters:
  - name: cluster_1
    connect_timeout: 0.250s
    type: STATIC
    lb_policy: LOAD_BALANCING_POLICY_CONFIG
    load_balancing_policy:
      policies:
      - typed_extension_config:
          name: envoy.load_balancers.unknown_lb
      - typed_extension_config:
          name: envoy.load_balancers.custom_lb
          typed_config:
            "@type": type.googleapis.com/test.integration.custom_lb.CustomLbConfig
    load_assignment:
      cluster_name: cluster_1
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 8000
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 8001
  )EOF");

  create(parseBootstrapFromV3Yaml(yaml));
  const auto& cluster = cluster_manager_->clusters().getCluster("cluster_1");
  EXPECT_NE(cluster, std::nullopt);
  EXPECT_TRUE(cluster->info()->loadBalancerConfig().has_value());
}

TEST_F(ClusterManagerImplTest, TcpHealthChecker) {
  const std::string yaml = R"EOF(
 static_resources:
  clusters:
  - name: cluster_1
    connect_timeout: 0.250s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      cluster_name: cluster_1
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11001
    health_checks:
    - timeout: 1s
      interval: 1s
      unhealthy_threshold: 2
      healthy_threshold: 2
      tcp_health_check:
        send:
          text: '01'
        receive:
          - text: '02'
  )EOF";

  Network::MockClientConnection* connection = new NiceMock<Network::MockClientConnection>();
  EXPECT_CALL(factory_.dispatcher_,
              createClientConnection_(
                  PointeesEq(*Network::Utility::resolveUrl("tcp://127.0.0.1:11001")), _, _, _))
      .WillOnce(Return(connection));
  create(parseBootstrapFromV3Yaml(yaml));
  factory_.tls_.shutdownThread();
}

TEST_F(ClusterManagerImplTest, HttpHealthChecker) {
  const std::string yaml = R"EOF(
 static_resources:
  clusters:
  - name: cluster_1
    connect_timeout: 0.250s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      cluster_name: cluster_1
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11001
    health_checks:
    - timeout: 1s
      interval: 1s
      unhealthy_threshold: 2
      healthy_threshold: 2
      http_health_check:
        path: "/healthcheck"
  )EOF";

  Network::MockClientConnection* connection = new NiceMock<Network::MockClientConnection>();
  EXPECT_CALL(factory_.dispatcher_,
              createClientConnection_(
                  PointeesEq(*Network::Utility::resolveUrl("tcp://127.0.0.1:11001")), _, _, _))
      .WillOnce(Return(connection));
  EXPECT_CALL(factory_.dispatcher_, deleteInDispatcherThread(_));
  create(parseBootstrapFromV3Yaml(yaml));
  factory_.tls_.shutdownThread();
  factory_.dispatcher_.to_delete_.clear();
}

TEST_F(ClusterManagerImplTest, UnknownCluster) {
  const std::string json = fmt::sprintf("{\"static_resources\":{%s}}",
                                        clustersJson({defaultStaticClusterJson("cluster_1")}));

  create(parseBootstrapFromV3Json(json));
  EXPECT_EQ(nullptr, cluster_manager_->getThreadLocalCluster("hello"));
  factory_.tls_.shutdownThread();
}

/**
 * Test that buffer limits are set on new TCP connections.
 */
TEST_F(ClusterManagerImplTest, VerifyBufferLimits) {
  const std::string yaml = R"EOF(
 static_resources:
  clusters:
  - name: cluster_1
    connect_timeout: 0.250s
    type: static
    lb_policy: round_robin
    per_connection_buffer_limit_bytes: 8192
    load_assignment:
      cluster_name: cluster_1
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11001
  )EOF";

  create(parseBootstrapFromV3Yaml(yaml));
  Network::MockClientConnection* connection = new NiceMock<Network::MockClientConnection>();
  EXPECT_CALL(*connection, setBufferLimits(8192));
  EXPECT_CALL(factory_.tls_.dispatcher_, createClientConnection_(_, _, _, _))
      .WillOnce(Return(connection));
  auto conn_data = cluster_manager_->getThreadLocalCluster("cluster_1")->tcpConn(nullptr);
  EXPECT_EQ(connection, conn_data.connection_.get());
  factory_.tls_.shutdownThread();
}

TEST_F(ClusterManagerImplTest, TwoEqualCommonLbConfigSharedPool) {
  create(defaultConfig());

  envoy::config::cluster::v3::Cluster::CommonLbConfig config_a;
  envoy::config::cluster::v3::Cluster::CommonLbConfig config_b;

  config_a.mutable_healthy_panic_threshold()->set_value(0.3);
  config_b.mutable_healthy_panic_threshold()->set_value(0.3);
  auto common_config_ptr_a = cluster_manager_->getCommonLbConfigPtr(config_a);
  auto common_config_ptr_b = cluster_manager_->getCommonLbConfigPtr(config_b);
  EXPECT_EQ(common_config_ptr_a, common_config_ptr_b);
}

TEST_F(ClusterManagerImplTest, TwoUnequalCommonLbConfigSharedPool) {
  create(defaultConfig());

  envoy::config::cluster::v3::Cluster::CommonLbConfig config_a;
  envoy::config::cluster::v3::Cluster::CommonLbConfig config_b;

  config_a.mutable_healthy_panic_threshold()->set_value(0.3);
  config_b.mutable_healthy_panic_threshold()->set_value(0.5);
  auto common_config_ptr_a = cluster_manager_->getCommonLbConfigPtr(config_a);
  auto common_config_ptr_b = cluster_manager_->getCommonLbConfigPtr(config_b);
  EXPECT_NE(common_config_ptr_a, common_config_ptr_b);
}

// Test that custom DNS resolver is used, when custom resolver is configured per cluster.
TEST_F(ClusterManagerImplTest, CustomDnsResolverSpecified) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      connect_timeout: 0.250s
      type: STRICT_DNS
      dns_resolution_config:
        resolvers:
          - socket_address:
              address: 1.2.3.4
              port_value: 80
  )EOF";

  std::shared_ptr<Network::MockDnsResolver> dns_resolver(new Network::MockDnsResolver());
  envoy::extensions::network::dns_resolver::cares::v3::CaresDnsResolverConfig cares;
  envoy::config::core::v3::Address resolvers;
  Network::Utility::addressToProtobufAddress(Network::Address::Ipv4Instance("1.2.3.4", 80),
                                             resolvers);
  cares.add_resolvers()->MergeFrom(resolvers);
  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  std::ignore = typed_dns_resolver_config.mutable_typed_config()->PackFrom(cares);
  typed_dns_resolver_config.set_name(std::string(Network::CaresDnsResolver));

  // As custom resolver is specified via field `dns_resolution_config.resolvers` in clusters
  // config, the method `createDnsResolver` is called once.
  EXPECT_CALL(dns_resolver_factory_, createDnsResolver(_, _, ProtoEq(typed_dns_resolver_config)))
      .WillOnce(Return(dns_resolver));

  Network::DnsResolver::ResolveCb dns_callback;
  Network::MockActiveDnsQuery active_dns_query;
  EXPECT_CALL(*dns_resolver, resolve(_, _, _))
      .WillRepeatedly(DoAll(SaveArg<2>(&dns_callback), Return(&active_dns_query)));
  create(parseBootstrapFromV3Yaml(yaml));
  factory_.tls_.shutdownThread();
}

// Test that custom DNS resolver is used, when custom resolver is configured per cluster,
// and multiple resolvers are configured.
TEST_F(ClusterManagerImplTest, CustomDnsResolverSpecifiedMultipleResolvers) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      connect_timeout: 0.250s
      type: STRICT_DNS
      dns_resolution_config:
        resolvers:
          - socket_address:
              address: 1.2.3.4
              port_value: 80
          - socket_address:
              address: 1.2.3.5
              port_value: 81
  )EOF";

  std::shared_ptr<Network::MockDnsResolver> dns_resolver(new Network::MockDnsResolver());
  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  envoy::extensions::network::dns_resolver::cares::v3::CaresDnsResolverConfig cares;
  envoy::config::core::v3::Address resolvers;
  Network::Utility::addressToProtobufAddress(Network::Address::Ipv4Instance("1.2.3.4", 80),
                                             resolvers);
  cares.add_resolvers()->MergeFrom(resolvers);
  Network::Utility::addressToProtobufAddress(Network::Address::Ipv4Instance("1.2.3.5", 81),
                                             resolvers);
  cares.add_resolvers()->MergeFrom(resolvers);
  std::ignore = typed_dns_resolver_config.mutable_typed_config()->PackFrom(cares);
  typed_dns_resolver_config.set_name(std::string(Network::CaresDnsResolver));

  // As custom resolver is specified via field `dns_resolution_config.resolvers` in clusters
  // config, the method `createDnsResolver` is called once.
  EXPECT_CALL(dns_resolver_factory_, createDnsResolver(_, _, ProtoEq(typed_dns_resolver_config)))
      .WillOnce(Return(dns_resolver));

  Network::DnsResolver::ResolveCb dns_callback;
  Network::MockActiveDnsQuery active_dns_query;
  EXPECT_CALL(*dns_resolver, resolve(_, _, _))
      .WillRepeatedly(DoAll(SaveArg<2>(&dns_callback), Return(&active_dns_query)));
  create(parseBootstrapFromV3Yaml(yaml));
  factory_.tls_.shutdownThread();
}

// Test that custom DNS resolver is used and overriding the specified deprecated field
// `dns_resolvers`.
TEST_F(ClusterManagerImplTest, CustomDnsResolverSpecifiedOveridingDeprecatedResolver) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      connect_timeout: 0.250s
      type: STRICT_DNS
      dns_resolvers:
      - socket_address:
          address: 1.2.3.4
          port_value: 80
      dns_resolution_config:
        resolvers:
          - socket_address:
              address: 1.2.3.5
              port_value: 81
  )EOF";

  std::shared_ptr<Network::MockDnsResolver> dns_resolver(new Network::MockDnsResolver());
  envoy::extensions::network::dns_resolver::cares::v3::CaresDnsResolverConfig cares;
  envoy::config::core::v3::Address resolvers;
  Network::Utility::addressToProtobufAddress(Network::Address::Ipv4Instance("1.2.3.5", 81),
                                             resolvers);
  cares.add_resolvers()->MergeFrom(resolvers);
  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  std::ignore = typed_dns_resolver_config.mutable_typed_config()->PackFrom(cares);
  typed_dns_resolver_config.set_name(std::string(Network::CaresDnsResolver));

  // As custom resolver is specified via field `dns_resolution_config.resolvers` in clusters
  // config, the method `createDnsResolver` is called once.
  EXPECT_CALL(dns_resolver_factory_, createDnsResolver(_, _, ProtoEq(typed_dns_resolver_config)))
      .WillOnce(Return(dns_resolver));

  Network::DnsResolver::ResolveCb dns_callback;
  Network::MockActiveDnsQuery active_dns_query;
  EXPECT_CALL(*dns_resolver, resolve(_, _, _))
      .WillRepeatedly(DoAll(SaveArg<2>(&dns_callback), Return(&active_dns_query)));
  create(parseBootstrapFromV3Yaml(yaml));
  factory_.tls_.shutdownThread();
}

// Test that custom DNS resolver with UDP lookups is used, when custom resolver is configured
// per cluster and `use_tcp_for_dns_lookups` is not specified.
TEST_F(ClusterManagerImplTest, UseUdpWithCustomDnsResolver) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      connect_timeout: 0.250s
      type: STRICT_DNS
      dns_resolution_config:
        resolvers:
          - socket_address:
              address: 1.2.3.4
              port_value: 80
  )EOF";

  std::shared_ptr<Network::MockDnsResolver> dns_resolver(new Network::MockDnsResolver());
  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  EXPECT_CALL(dns_resolver_factory_, createDnsResolver(_, _, _))
      .WillOnce(DoAll(SaveArg<2>(&typed_dns_resolver_config), Return(dns_resolver)));

  Network::DnsResolver::ResolveCb dns_callback;
  Network::MockActiveDnsQuery active_dns_query;
  EXPECT_CALL(*dns_resolver, resolve(_, _, _))
      .WillRepeatedly(DoAll(SaveArg<2>(&dns_callback), Return(&active_dns_query)));
  create(parseBootstrapFromV3Yaml(yaml));

  envoy::extensions::network::dns_resolver::cares::v3::CaresDnsResolverConfig cares;
  verifyCaresDnsConfigAndUnpack(typed_dns_resolver_config, cares);
  EXPECT_EQ(false, cares.dns_resolver_options().use_tcp_for_dns_lookups());
  factory_.tls_.shutdownThread();
}

// Test that custom DNS resolver with TCP lookups is used, when custom resolver is configured
// per cluster and `use_tcp_for_dns_lookups` (deprecated field) is specified as true.
TEST_F(ClusterManagerImplTest, UseTcpWithCustomDnsResolverViaDeprecatedField) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      use_tcp_for_dns_lookups: true
      connect_timeout: 0.250s
      type: STRICT_DNS
      dns_resolvers:
      - socket_address:
          address: 1.2.3.4
          port_value: 80
  )EOF";

  std::shared_ptr<Network::MockDnsResolver> dns_resolver(new Network::MockDnsResolver());
  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  EXPECT_CALL(dns_resolver_factory_, createDnsResolver(_, _, _))
      .WillOnce(DoAll(SaveArg<2>(&typed_dns_resolver_config), Return(dns_resolver)));

  Network::DnsResolver::ResolveCb dns_callback;
  Network::MockActiveDnsQuery active_dns_query;
  EXPECT_CALL(*dns_resolver, resolve(_, _, _))
      .WillRepeatedly(DoAll(SaveArg<2>(&dns_callback), Return(&active_dns_query)));
  create(parseBootstrapFromV3Yaml(yaml));

  envoy::extensions::network::dns_resolver::cares::v3::CaresDnsResolverConfig cares;
  verifyCaresDnsConfigAndUnpack(typed_dns_resolver_config, cares);
  EXPECT_EQ(true, cares.dns_resolver_options().use_tcp_for_dns_lookups());
  factory_.tls_.shutdownThread();
}

// Test that custom DNS resolver with UDP lookups is used, when custom resolver is configured
// per cluster and `use_tcp_for_dns_lookups` is specified as true but is overridden
// by dns_resolution_config.dns_resolver_options.use_tcp_for_dns_lookups which is set as false.
TEST_F(ClusterManagerImplTest, UseUdpWithCustomDnsResolverDeprecatedFieldOverridden) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      use_tcp_for_dns_lookups: true
      connect_timeout: 0.250s
      type: STRICT_DNS
      dns_resolution_config:
        dns_resolver_options:
          use_tcp_for_dns_lookups: false
        resolvers:
          - socket_address:
              address: 1.2.3.4
              port_value: 80
  )EOF";

  std::shared_ptr<Network::MockDnsResolver> dns_resolver(new Network::MockDnsResolver());
  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  EXPECT_CALL(dns_resolver_factory_, createDnsResolver(_, _, _))
      .WillOnce(DoAll(SaveArg<2>(&typed_dns_resolver_config), Return(dns_resolver)));

  Network::DnsResolver::ResolveCb dns_callback;
  Network::MockActiveDnsQuery active_dns_query;
  EXPECT_CALL(*dns_resolver, resolve(_, _, _))
      .WillRepeatedly(DoAll(SaveArg<2>(&dns_callback), Return(&active_dns_query)));
  create(parseBootstrapFromV3Yaml(yaml));
  envoy::extensions::network::dns_resolver::cares::v3::CaresDnsResolverConfig cares;
  verifyCaresDnsConfigAndUnpack(typed_dns_resolver_config, cares);
  EXPECT_EQ(false, cares.dns_resolver_options().use_tcp_for_dns_lookups());
  factory_.tls_.shutdownThread();
}

// Test that custom DNS resolver with TCP lookups is used, when custom resolver is configured
// per cluster and `use_tcp_for_dns_lookups` is specified as false but is overridden
// by dns_resolution_config.dns_resolver_options.use_tcp_for_dns_lookups which is specified as true.
TEST_F(ClusterManagerImplTest, UseTcpWithCustomDnsResolverDeprecatedFieldOverridden) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      use_tcp_for_dns_lookups: false
      connect_timeout: 0.250s
      type: STRICT_DNS
      dns_resolution_config:
        dns_resolver_options:
          use_tcp_for_dns_lookups: true
        resolvers:
          - socket_address:
              address: 1.2.3.4
              port_value: 80
  )EOF";

  std::shared_ptr<Network::MockDnsResolver> dns_resolver(new Network::MockDnsResolver());
  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  EXPECT_CALL(dns_resolver_factory_, createDnsResolver(_, _, _))
      .WillOnce(DoAll(SaveArg<2>(&typed_dns_resolver_config), Return(dns_resolver)));

  Network::DnsResolver::ResolveCb dns_callback;
  Network::MockActiveDnsQuery active_dns_query;
  EXPECT_CALL(*dns_resolver, resolve(_, _, _))
      .WillRepeatedly(DoAll(SaveArg<2>(&dns_callback), Return(&active_dns_query)));
  create(parseBootstrapFromV3Yaml(yaml));

  envoy::extensions::network::dns_resolver::cares::v3::CaresDnsResolverConfig cares;
  verifyCaresDnsConfigAndUnpack(typed_dns_resolver_config, cares);
  EXPECT_EQ(true, cares.dns_resolver_options().use_tcp_for_dns_lookups());
  factory_.tls_.shutdownThread();
}

// Test that custom DNS resolver with TCP lookups is used, when custom resolver is configured
// per cluster and `dns_resolution_config.dns_resolver_options.use_tcp_for_dns_lookups` is enabled
// for that cluster.
TEST_F(ClusterManagerImplTest, UseTcpWithCustomDnsResolver) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      connect_timeout: 0.250s
      type: STRICT_DNS
      dns_resolution_config:
        dns_resolver_options:
          use_tcp_for_dns_lookups: true
        resolvers:
          - socket_address:
              address: 1.2.3.4
              port_value: 80
  )EOF";

  std::shared_ptr<Network::MockDnsResolver> dns_resolver(new Network::MockDnsResolver());
  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  EXPECT_CALL(dns_resolver_factory_, createDnsResolver(_, _, _))
      .WillOnce(DoAll(SaveArg<2>(&typed_dns_resolver_config), Return(dns_resolver)));

  Network::DnsResolver::ResolveCb dns_callback;
  Network::MockActiveDnsQuery active_dns_query;
  EXPECT_CALL(*dns_resolver, resolve(_, _, _))
      .WillRepeatedly(DoAll(SaveArg<2>(&dns_callback), Return(&active_dns_query)));
  create(parseBootstrapFromV3Yaml(yaml));

  envoy::extensions::network::dns_resolver::cares::v3::CaresDnsResolverConfig cares;
  verifyCaresDnsConfigAndUnpack(typed_dns_resolver_config, cares);
  EXPECT_EQ(true, cares.dns_resolver_options().use_tcp_for_dns_lookups());
  factory_.tls_.shutdownThread();
}

// Test that custom DNS resolver with default search domain, when custom resolver is configured
// per cluster and `no_default_search_domain` is not specified.
TEST_F(ClusterManagerImplTest, DefaultSearchDomainWithCustomDnsResolver) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      connect_timeout: 0.250s
      type: STRICT_DNS
      dns_resolution_config:
        resolvers:
          - socket_address:
              address: 1.2.3.4
              port_value: 80
  )EOF";

  std::shared_ptr<Network::MockDnsResolver> dns_resolver(new Network::MockDnsResolver());
  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  EXPECT_CALL(dns_resolver_factory_, createDnsResolver(_, _, _))
      .WillOnce(DoAll(SaveArg<2>(&typed_dns_resolver_config), Return(dns_resolver)));

  Network::DnsResolver::ResolveCb dns_callback;
  Network::MockActiveDnsQuery active_dns_query;
  EXPECT_CALL(*dns_resolver, resolve(_, _, _))
      .WillRepeatedly(DoAll(SaveArg<2>(&dns_callback), Return(&active_dns_query)));
  create(parseBootstrapFromV3Yaml(yaml));

  envoy::extensions::network::dns_resolver::cares::v3::CaresDnsResolverConfig cares;
  verifyCaresDnsConfigAndUnpack(typed_dns_resolver_config, cares);
  EXPECT_EQ(false, cares.dns_resolver_options().no_default_search_domain());
  factory_.tls_.shutdownThread();
}

// Test that custom DNS resolver with default search domain, when custom resolver is configured
// per cluster and `no_default_search_domain` is specified as false.
TEST_F(ClusterManagerImplTest, DefaultSearchDomainWithCustomDnsResolverWithConfig) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      connect_timeout: 0.250s
      type: STRICT_DNS
      dns_resolution_config:
        dns_resolver_options:
          no_default_search_domain: false
        resolvers:
          - socket_address:
              address: 1.2.3.4
              port_value: 80
  )EOF";

  std::shared_ptr<Network::MockDnsResolver> dns_resolver(new Network::MockDnsResolver());
  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  EXPECT_CALL(dns_resolver_factory_, createDnsResolver(_, _, _))
      .WillOnce(DoAll(SaveArg<2>(&typed_dns_resolver_config), Return(dns_resolver)));

  Network::DnsResolver::ResolveCb dns_callback;
  Network::MockActiveDnsQuery active_dns_query;
  EXPECT_CALL(*dns_resolver, resolve(_, _, _))
      .WillRepeatedly(DoAll(SaveArg<2>(&dns_callback), Return(&active_dns_query)));
  create(parseBootstrapFromV3Yaml(yaml));

  envoy::extensions::network::dns_resolver::cares::v3::CaresDnsResolverConfig cares;
  verifyCaresDnsConfigAndUnpack(typed_dns_resolver_config, cares);
  EXPECT_EQ(false, cares.dns_resolver_options().no_default_search_domain());
  factory_.tls_.shutdownThread();
}

// Test that custom DNS resolver with no default search domain, when custom resolver is
// configured per cluster and `no_default_search_domain` is specified as true.
TEST_F(ClusterManagerImplTest, NoDefaultSearchDomainWithCustomDnsResolver) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      connect_timeout: 0.250s
      type: STRICT_DNS
      dns_resolution_config:
        dns_resolver_options:
          no_default_search_domain: true
        resolvers:
          - socket_address:
              address: 1.2.3.4
              port_value: 80
  )EOF";

  std::shared_ptr<Network::MockDnsResolver> dns_resolver(new Network::MockDnsResolver());
  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  EXPECT_CALL(dns_resolver_factory_, createDnsResolver(_, _, _))
      .WillOnce(DoAll(SaveArg<2>(&typed_dns_resolver_config), Return(dns_resolver)));

  Network::DnsResolver::ResolveCb dns_callback;
  Network::MockActiveDnsQuery active_dns_query;
  EXPECT_CALL(*dns_resolver, resolve(_, _, _))
      .WillRepeatedly(DoAll(SaveArg<2>(&dns_callback), Return(&active_dns_query)));
  create(parseBootstrapFromV3Yaml(yaml));

  envoy::extensions::network::dns_resolver::cares::v3::CaresDnsResolverConfig cares;
  verifyCaresDnsConfigAndUnpack(typed_dns_resolver_config, cares);
  EXPECT_EQ(true, cares.dns_resolver_options().no_default_search_domain());
  factory_.tls_.shutdownThread();
}

// Test that typed_dns_resolver_config is specified and is used.
TEST_F(ClusterManagerImplTest, TypedDnsResolverConfigSpecified) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      connect_timeout: 0.250s
      type: STRICT_DNS
      typed_dns_resolver_config:
        name: envoy.network.dns_resolver.cares
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.network.dns_resolver.cares.v3.CaresDnsResolverConfig
          resolvers:
          - socket_address:
              address: "1.2.3.4"
              port_value: 80
          dns_resolver_options:
            use_tcp_for_dns_lookups: true
            no_default_search_domain: true
  )EOF";

  std::shared_ptr<Network::MockDnsResolver> dns_resolver(new Network::MockDnsResolver());
  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  EXPECT_CALL(dns_resolver_factory_, createDnsResolver(_, _, _))
      .WillOnce(DoAll(SaveArg<2>(&typed_dns_resolver_config), Return(dns_resolver)));

  Network::DnsResolver::ResolveCb dns_callback;
  Network::MockActiveDnsQuery active_dns_query;
  EXPECT_CALL(*dns_resolver, resolve(_, _, _))
      .WillRepeatedly(DoAll(SaveArg<2>(&dns_callback), Return(&active_dns_query)));
  create(parseBootstrapFromV3Yaml(yaml));

  envoy::extensions::network::dns_resolver::cares::v3::CaresDnsResolverConfig cares;
  verifyCaresDnsConfigAndUnpack(typed_dns_resolver_config, cares);
  envoy::config::core::v3::Address resolvers;
  Network::Utility::addressToProtobufAddress(Network::Address::Ipv4Instance("1.2.3.4", 80),
                                             resolvers);
  EXPECT_EQ(true, cares.dns_resolver_options().use_tcp_for_dns_lookups());
  EXPECT_EQ(true, cares.dns_resolver_options().no_default_search_domain());
  EXPECT_EQ(true, TestUtility::protoEqual(cares.resolvers(0), resolvers));
  factory_.tls_.shutdownThread();
}

// Test that resolvers in typed_dns_resolver_config is specified and is used.
TEST_F(ClusterManagerImplTest, TypedDnsResolverConfigResolversSpecified) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      connect_timeout: 0.250s
      type: STRICT_DNS
      typed_dns_resolver_config:
        name: envoy.network.dns_resolver.cares
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.network.dns_resolver.cares.v3.CaresDnsResolverConfig
          resolvers:
          - socket_address:
              address: "1.2.3.4"
              port_value: 80
  )EOF";

  std::shared_ptr<Network::MockDnsResolver> dns_resolver(new Network::MockDnsResolver());
  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  EXPECT_CALL(dns_resolver_factory_, createDnsResolver(_, _, _))
      .WillOnce(DoAll(SaveArg<2>(&typed_dns_resolver_config), Return(dns_resolver)));

  Network::DnsResolver::ResolveCb dns_callback;
  Network::MockActiveDnsQuery active_dns_query;
  EXPECT_CALL(*dns_resolver, resolve(_, _, _))
      .WillRepeatedly(DoAll(SaveArg<2>(&dns_callback), Return(&active_dns_query)));
  create(parseBootstrapFromV3Yaml(yaml));

  envoy::extensions::network::dns_resolver::cares::v3::CaresDnsResolverConfig cares;
  verifyCaresDnsConfigAndUnpack(typed_dns_resolver_config, cares);
  envoy::config::core::v3::Address resolvers;
  Network::Utility::addressToProtobufAddress(Network::Address::Ipv4Instance("1.2.3.4", 80),
                                             resolvers);
  EXPECT_EQ(false, cares.dns_resolver_options().use_tcp_for_dns_lookups());
  EXPECT_EQ(false, cares.dns_resolver_options().no_default_search_domain());
  EXPECT_EQ(true, TestUtility::protoEqual(cares.resolvers(0), resolvers));
  factory_.tls_.shutdownThread();
}

// Test that multiple resolvers in typed_dns_resolver_config is specified and is used.
TEST_F(ClusterManagerImplTest, TypedDnsResolverConfigMultipleResolversSpecified) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      connect_timeout: 0.250s
      type: STRICT_DNS
      typed_dns_resolver_config:
        name: envoy.network.dns_resolver.cares
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.network.dns_resolver.cares.v3.CaresDnsResolverConfig
          resolvers:
          - socket_address:
              address: "1.2.3.4"
              port_value: 80
          - socket_address:
              address: "1.2.3.5"
              port_value: 81
  )EOF";

  std::shared_ptr<Network::MockDnsResolver> dns_resolver(new Network::MockDnsResolver());
  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  EXPECT_CALL(dns_resolver_factory_, createDnsResolver(_, _, _))
      .WillOnce(DoAll(SaveArg<2>(&typed_dns_resolver_config), Return(dns_resolver)));

  Network::DnsResolver::ResolveCb dns_callback;
  Network::MockActiveDnsQuery active_dns_query;
  EXPECT_CALL(*dns_resolver, resolve(_, _, _))
      .WillRepeatedly(DoAll(SaveArg<2>(&dns_callback), Return(&active_dns_query)));
  create(parseBootstrapFromV3Yaml(yaml));

  envoy::extensions::network::dns_resolver::cares::v3::CaresDnsResolverConfig cares;
  verifyCaresDnsConfigAndUnpack(typed_dns_resolver_config, cares);
  envoy::config::core::v3::Address resolvers;
  Network::Utility::addressToProtobufAddress(Network::Address::Ipv4Instance("1.2.3.4", 80),
                                             resolvers);
  EXPECT_EQ(false, cares.dns_resolver_options().use_tcp_for_dns_lookups());
  EXPECT_EQ(false, cares.dns_resolver_options().no_default_search_domain());
  EXPECT_EQ(true, TestUtility::protoEqual(cares.resolvers(0), resolvers));
  Network::Utility::addressToProtobufAddress(Network::Address::Ipv4Instance("1.2.3.5", 81),
                                             resolvers);
  EXPECT_EQ(true, TestUtility::protoEqual(cares.resolvers(1), resolvers));
  factory_.tls_.shutdownThread();
}

// Test that dns_resolver_options in typed_dns_resolver_config is specified and is used.
TEST_F(ClusterManagerImplTest, TypedDnsResolverConfigResolverOptionsSpecified) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      connect_timeout: 0.250s
      type: STRICT_DNS
      typed_dns_resolver_config:
        name: envoy.network.dns_resolver.cares
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.network.dns_resolver.cares.v3.CaresDnsResolverConfig
          dns_resolver_options:
            use_tcp_for_dns_lookups: true
            no_default_search_domain: true
  )EOF";

  std::shared_ptr<Network::MockDnsResolver> dns_resolver(new Network::MockDnsResolver());
  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  EXPECT_CALL(dns_resolver_factory_, createDnsResolver(_, _, _))
      .WillOnce(DoAll(SaveArg<2>(&typed_dns_resolver_config), Return(dns_resolver)));

  Network::DnsResolver::ResolveCb dns_callback;
  Network::MockActiveDnsQuery active_dns_query;
  EXPECT_CALL(*dns_resolver, resolve(_, _, _))
      .WillRepeatedly(DoAll(SaveArg<2>(&dns_callback), Return(&active_dns_query)));
  create(parseBootstrapFromV3Yaml(yaml));

  envoy::extensions::network::dns_resolver::cares::v3::CaresDnsResolverConfig cares;
  verifyCaresDnsConfigAndUnpack(typed_dns_resolver_config, cares);
  EXPECT_EQ(true, cares.dns_resolver_options().use_tcp_for_dns_lookups());
  EXPECT_EQ(true, cares.dns_resolver_options().no_default_search_domain());
  EXPECT_EQ(0, cares.resolvers().size());
  factory_.tls_.shutdownThread();
}

// Test that when typed_dns_resolver_config is specified, it is used. All other deprecated
// configurations are ignored, which includes dns_resolvers, use_tcp_for_dns_lookups, and
// dns_resolution_config.
TEST_F(ClusterManagerImplTest, TypedDnsResolverConfigSpecifiedOveridingDeprecatedConfig) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      connect_timeout: 0.250s
      type: STRICT_DNS
      dns_resolvers:
      - socket_address:
          address: 1.2.3.4
          port_value: 80
      use_tcp_for_dns_lookups: false
      dns_resolution_config:
        resolvers:
          - socket_address:
              address: 1.2.3.5
              port_value: 81
        dns_resolver_options:
          use_tcp_for_dns_lookups: false
          no_default_search_domain: false
      typed_dns_resolver_config:
        name: envoy.network.dns_resolver.cares
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.network.dns_resolver.cares.v3.CaresDnsResolverConfig
          resolvers:
          - socket_address:
              address: "9.10.11.12"
              port_value: 100
          - socket_address:
              address: "5.6.7.8"
              port_value: 200
          dns_resolver_options:
            use_tcp_for_dns_lookups: true
            no_default_search_domain: true
  )EOF";

  std::shared_ptr<Network::MockDnsResolver> dns_resolver(new Network::MockDnsResolver());
  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  EXPECT_CALL(dns_resolver_factory_, createDnsResolver(_, _, _))
      .WillOnce(DoAll(SaveArg<2>(&typed_dns_resolver_config), Return(dns_resolver)));

  Network::DnsResolver::ResolveCb dns_callback;
  Network::MockActiveDnsQuery active_dns_query;
  EXPECT_CALL(*dns_resolver, resolve(_, _, _))
      .WillRepeatedly(DoAll(SaveArg<2>(&dns_callback), Return(&active_dns_query)));
  create(parseBootstrapFromV3Yaml(yaml));

  envoy::extensions::network::dns_resolver::cares::v3::CaresDnsResolverConfig cares;
  verifyCaresDnsConfigAndUnpack(typed_dns_resolver_config, cares);
  envoy::config::core::v3::Address resolvers;
  Network::Utility::addressToProtobufAddress(Network::Address::Ipv4Instance("9.10.11.12", 100),
                                             resolvers);
  EXPECT_EQ(true, cares.dns_resolver_options().use_tcp_for_dns_lookups());
  EXPECT_EQ(true, cares.dns_resolver_options().no_default_search_domain());
  EXPECT_EQ(true, TestUtility::protoEqual(cares.resolvers(0), resolvers));
  Network::Utility::addressToProtobufAddress(Network::Address::Ipv4Instance("5.6.7.8", 200),
                                             resolvers);
  EXPECT_EQ(true, TestUtility::protoEqual(cares.resolvers(1), resolvers));
  factory_.tls_.shutdownThread();
}

TEST_F(ClusterManagerImplTest, OriginalDstInitialization) {
  const std::string yaml = R"EOF(
  {
    "static_resources": {
      "clusters": [
        {
          "name": "cluster_1",
          "connect_timeout": "0.250s",
          "type": "original_dst",
          "lb_policy": "cluster_provided"
        }
      ]
    }
  }
  )EOF";

  ReadyWatcher initialized;
  EXPECT_CALL(initialized, ready());

  create(parseBootstrapFromV3Yaml(yaml));

  // Set up for an initialize callback.
  cluster_manager_->setInitializedCb([&]() -> void { initialized.ready(); });
  const auto all_clusters = cluster_manager_->clusters();
  EXPECT_TRUE(all_clusters.warming_clusters_.empty());
  EXPECT_EQ(all_clusters.active_clusters_.size(), 1);
  EXPECT_FALSE(all_clusters.active_clusters_.at("cluster_1").get().info()->addedViaApi());

  // Test for no hosts returning the correct values before we have hosts.
  EXPECT_EQ(std::nullopt,
            cluster_manager_->getThreadLocalCluster("cluster_1")
                ->httpConnPool(
                    cluster_manager_->getThreadLocalCluster("cluster_1")->chooseHost(nullptr).host,
                    ResourcePriority::Default, Http::Protocol::Http11, nullptr));
  EXPECT_EQ(std::nullopt,
            cluster_manager_->getThreadLocalCluster("cluster_1")
                ->tcpConnPool(
                    cluster_manager_->getThreadLocalCluster("cluster_1")->chooseHost(nullptr).host,
                    ResourcePriority::Default, nullptr));
  EXPECT_EQ(nullptr,
            cluster_manager_->getThreadLocalCluster("cluster_1")->tcpConn(nullptr).connection_);
  EXPECT_EQ(3UL, factory_.stats_.counter("cluster.cluster_1.upstream_cx_none_healthy").value());

  factory_.tls_.shutdownThread();
}

TEST_F(ClusterManagerImplTest, GetActiveOrWarmingCluster) {
  // Start with a static cluster.
  const std::string bootstrap_yaml = R"EOF(
  static_resources:
    clusters:
    - name: static_cluster
      connect_timeout: 0.250s
      type: static
      lb_policy: round_robin
      load_assignment:
        cluster_name: static_cluster
        endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11001
  )EOF";
  create(parseBootstrapFromV3Yaml(bootstrap_yaml));

  // Static cluster should be active.
  EXPECT_NE(std::nullopt, cluster_manager_->getActiveCluster("static_cluster"));
  EXPECT_NE(std::nullopt, cluster_manager_->getActiveOrWarmingCluster("static_cluster"));
  EXPECT_EQ(std::nullopt, cluster_manager_->getActiveOrWarmingCluster("non_existent_cluster"));

  // Now, add a dynamic cluster. It will start in warming state.
  const std::string warming_cluster_yaml = R"EOF(
    name: warming_cluster
    connect_timeout: 0.250s
    type: EDS
    eds_cluster_config:
      eds_config:
        api_config_source:
          api_type: GRPC
          grpc_services:
            envoy_grpc:
              cluster_name: static_cluster
  )EOF";
  auto warming_cluster_config = parseClusterFromV3Yaml(warming_cluster_yaml);

  // Mock the cluster creation for the warming cluster.
  std::shared_ptr<MockClusterMockPrioritySet> warming_cluster =
      std::make_shared<NiceMock<MockClusterMockPrioritySet>>();
  warming_cluster->info_->name_ = "warming_cluster";
  std::function<void()> cluster_init_callback;
  EXPECT_CALL(*warming_cluster, initialize(_)).WillOnce(SaveArg<0>(&cluster_init_callback));
  EXPECT_CALL(factory_, clusterFromProto_(ProtoEq(warming_cluster_config), _, true))
      .WillOnce(Return(std::make_pair(warming_cluster, nullptr)));

  // Add the cluster.
  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(warming_cluster_config, "version1"));

  // The cluster should be in warming, not active.
  EXPECT_EQ(std::nullopt, cluster_manager_->getActiveCluster("warming_cluster"));
  OptRef<const Cluster> cluster = cluster_manager_->getActiveOrWarmingCluster("warming_cluster");
  EXPECT_NE(std::nullopt, cluster);
  EXPECT_EQ("warming_cluster", cluster->info()->name());

  // Finish initialization. This should move it to active.
  cluster_init_callback();

  // Now the cluster should be active.
  cluster = cluster_manager_->getActiveCluster("warming_cluster");
  EXPECT_NE(std::nullopt, cluster);
  EXPECT_EQ("warming_cluster", cluster->info()->name());
  cluster = cluster_manager_->getActiveOrWarmingCluster("warming_cluster");
  EXPECT_NE(std::nullopt, cluster);
  EXPECT_EQ("warming_cluster", cluster->info()->name());
}

TEST_F(ClusterManagerImplTest, UpstreamSocketOptionsPassedToTcpConnPool) {
  createWithBasicStaticCluster();
  NiceMock<MockLoadBalancerContext> context;

  auto to_create = new Tcp::ConnectionPool::MockInstance();
  Network::Socket::OptionsSharedPtr options_to_return =
      Network::SocketOptionFactory::buildIpTransparentOptions();

  EXPECT_CALL(context, upstreamSocketOptions()).WillOnce(Return(options_to_return));
  EXPECT_CALL(factory_, allocateTcpConnPool_(_)).WillOnce(Return(to_create));
  EXPECT_CALL(*to_create, addIdleCallback(_));

  auto opt_cp = cluster_manager_->getThreadLocalCluster("cluster_1")
                    ->tcpConnPool(ResourcePriority::Default, &context);
  EXPECT_TRUE(opt_cp.has_value());
}

TEST_F(ClusterManagerImplTest, SelectOverrideHostTestNoOverrideHost) {
  createWithBasicStaticCluster();
  NiceMock<MockLoadBalancerContext> context;

  auto to_create = new Tcp::ConnectionPool::MockInstance();

  EXPECT_CALL(context, overrideHostToSelect())
      .WillOnce(Return(OptRef<const Upstream::LoadBalancerContext::OverrideHost>()));

  EXPECT_CALL(factory_, allocateTcpConnPool_(_)).WillOnce(Return(to_create));
  EXPECT_CALL(*to_create, addIdleCallback(_));

  auto opt_cp = cluster_manager_->getThreadLocalCluster("cluster_1")
                    ->tcpConnPool(ResourcePriority::Default, &context);
  EXPECT_TRUE(opt_cp.has_value());
}

TEST_F(ClusterManagerImplTest, SelectOverrideHostTestWithOverrideHost) {
  createWithBasicStaticCluster();
  NiceMock<MockLoadBalancerContext> context;

  auto to_create = new Tcp::ConnectionPool::MockInstance();

  Upstream::LoadBalancerContext::OverrideHost override_host_11001{"127.0.0.1:11001", false};
  EXPECT_CALL(context, overrideHostToSelect())
      .WillRepeatedly(
          Return(OptRef<const Upstream::LoadBalancerContext::OverrideHost>(override_host_11001)));

  EXPECT_CALL(factory_, allocateTcpConnPool_(_)).WillOnce([&](HostConstSharedPtr host) {
    EXPECT_EQ("127.0.0.1:11001", host->address()->asStringView());
    return to_create;
  });
  EXPECT_CALL(*to_create, addIdleCallback(_));

  auto opt_cp_1 = cluster_manager_->getThreadLocalCluster("cluster_1")
                      ->tcpConnPool(ResourcePriority::Default, &context);
  EXPECT_TRUE(opt_cp_1.has_value());

  auto opt_cp_2 = cluster_manager_->getThreadLocalCluster("cluster_1")
                      ->tcpConnPool(ResourcePriority::Default, &context);
  EXPECT_TRUE(opt_cp_2.has_value());

  auto opt_cp_3 = cluster_manager_->getThreadLocalCluster("cluster_1")
                      ->tcpConnPool(ResourcePriority::Default, &context);
  EXPECT_TRUE(opt_cp_3.has_value());
}

TEST_F(ClusterManagerImplTest, SelectOverrideHostTestWithNonExistingHost) {
  createWithBasicStaticCluster();
  NiceMock<MockLoadBalancerContext> context;

  auto to_create = new Tcp::ConnectionPool::MockInstance();

  Upstream::LoadBalancerContext::OverrideHost override_host_non_existing{"127.0.0.2:12345", false};
  EXPECT_CALL(context, overrideHostToSelect())
      .WillRepeatedly(Return(
          OptRef<const Upstream::LoadBalancerContext::OverrideHost>(override_host_non_existing)));

  EXPECT_CALL(factory_, allocateTcpConnPool_(_)).WillOnce([&](HostConstSharedPtr host) {
    EXPECT_THAT(host->address()->asStringView(),
                testing::AnyOf("127.0.0.1:11001", "127.0.0.1:11002"));
    return to_create;
  });
  EXPECT_CALL(*to_create, addIdleCallback(_));

  auto opt_cp = cluster_manager_->getThreadLocalCluster("cluster_1")
                    ->tcpConnPool(ResourcePriority::Default, &context);
  EXPECT_TRUE(opt_cp.has_value());
}

TEST_F(ClusterManagerImplTest, SelectOverrideHostTestWithNonExistingHostStrict) {
  createWithBasicStaticCluster();
  NiceMock<MockLoadBalancerContext> context;

  Upstream::LoadBalancerContext::OverrideHost override_host_strict{"127.0.0.2:12345", true};
  EXPECT_CALL(context, overrideHostToSelect())
      .WillRepeatedly(
          Return(OptRef<const Upstream::LoadBalancerContext::OverrideHost>(override_host_strict)));

  // Requested upstream host 127.0.0.2:12345 is not part of the cluster.
  // Connection pool should not be created.
  EXPECT_CALL(factory_, allocateTcpConnPool_(_)).Times(0);

  auto opt_cp = cluster_manager_->getThreadLocalCluster("cluster_1")
                    ->tcpConnPool(ResourcePriority::Default, &context);
  EXPECT_FALSE(opt_cp.has_value());
}

TEST_F(ClusterManagerImplTest, StrictOverrideHostNotFoundReturnsCustomFailureStatus) {
  createWithBasicStaticCluster();
  NiceMock<MockLoadBalancerContext> context;

  // Non-existing host with strict mode and custom failure status (421).
  Upstream::LoadBalancerContext::OverrideHost override_host{"127.0.0.2:12345", true,
                                                            Http::Code::MisdirectedRequest};
  EXPECT_CALL(context, overrideHostToSelect())
      .WillRepeatedly(
          Return(OptRef<const Upstream::LoadBalancerContext::OverrideHost>(override_host)));

  auto result = cluster_manager_->getThreadLocalCluster("cluster_1")->chooseHost(&context);
  EXPECT_EQ(nullptr, result.host);
  ASSERT_TRUE(result.failure_status.has_value());
  EXPECT_EQ(Http::Code::MisdirectedRequest, result.failure_status.value());
}

TEST_F(ClusterManagerImplTest, UpstreamSocketOptionsPassedToConnPool) {
  createWithBasicStaticCluster();
  NiceMock<MockLoadBalancerContext> context;

  Http::ConnectionPool::MockInstance* to_create =
      new NiceMock<Http::ConnectionPool::MockInstance>();
  Network::Socket::OptionsSharedPtr options_to_return =
      Network::SocketOptionFactory::buildIpTransparentOptions();

  EXPECT_CALL(context, upstreamSocketOptions()).WillOnce(Return(options_to_return));
  EXPECT_CALL(factory_, allocateConnPool_(_, _, _, _, _, _, _)).WillOnce(Return(to_create));

  auto opt_cp =
      cluster_manager_->getThreadLocalCluster("cluster_1")
          ->httpConnPool(
              cluster_manager_->getThreadLocalCluster("cluster_1")->chooseHost(nullptr).host,
              ResourcePriority::Default, Http::Protocol::Http11, &context);
  EXPECT_TRUE(opt_cp.has_value());
}

TEST_F(ClusterManagerImplTest, UpstreamSocketOptionsUsedInConnPoolHash) {
  NiceMock<MockLoadBalancerContext> context1;
  NiceMock<MockLoadBalancerContext> context2;

  createWithBasicStaticCluster();

  // NOTE: many of these socket options are not available on Windows, so if changing the socket
  // options used below, ensure they are available on Windows and Linux, as otherwise, the option
  // won't affect the hash key (because if the socket option isn't available on the given platform,
  // an empty SocketOptionImpl is used instead) and the test will end up using the same connection
  // pool for different options, instead of different connection pool.
  // See https://github.com/envoyproxy/envoy/issues/30360 for details.
  Network::Socket::OptionsSharedPtr options1 =
      Network::SocketOptionFactory::buildTcpKeepaliveOptions({});
  Network::Socket::OptionsSharedPtr options2 =
      Network::SocketOptionFactory::buildIpPacketInfoOptions();
  Http::ConnectionPool::MockInstance* to_create1 =
      new NiceMock<Http::ConnectionPool::MockInstance>();
  Http::ConnectionPool::MockInstance* to_create2 =
      new NiceMock<Http::ConnectionPool::MockInstance>();

  EXPECT_CALL(context1, upstreamSocketOptions()).WillOnce(Return(options1));
  EXPECT_CALL(factory_, allocateConnPool_(_, _, _, _, _, _, _)).WillOnce(Return(to_create1));
  Http::ConnectionPool::Instance* cp1 = HttpPoolDataPeer::getPool(
      cluster_manager_->getThreadLocalCluster("cluster_1")
          ->httpConnPool(
              cluster_manager_->getThreadLocalCluster("cluster_1")->chooseHost(nullptr).host,
              ResourcePriority::Default, Http::Protocol::Http11, &context1));
  EXPECT_NE(nullptr, cp1);

  EXPECT_CALL(context2, upstreamSocketOptions()).WillOnce(Return(options2));
  EXPECT_CALL(factory_, allocateConnPool_(_, _, _, _, _, _, _)).WillOnce(Return(to_create2));
  Http::ConnectionPool::Instance* cp2 = HttpPoolDataPeer::getPool(
      cluster_manager_->getThreadLocalCluster("cluster_1")
          ->httpConnPool(
              cluster_manager_->getThreadLocalCluster("cluster_1")->chooseHost(nullptr).host,
              ResourcePriority::Default, Http::Protocol::Http11, &context2));
  EXPECT_NE(nullptr, cp2);

  // The different upstream options should lead to different hashKeys, thus different pools.
  EXPECT_NE(cp1, cp2);

  EXPECT_CALL(context1, upstreamSocketOptions()).WillOnce(Return(options1));
  Http::ConnectionPool::Instance* should_be_cp1 = HttpPoolDataPeer::getPool(
      cluster_manager_->getThreadLocalCluster("cluster_1")
          ->httpConnPool(
              cluster_manager_->getThreadLocalCluster("cluster_1")->chooseHost(nullptr).host,
              ResourcePriority::Default, Http::Protocol::Http11, &context1));

  EXPECT_CALL(context2, upstreamSocketOptions()).WillOnce(Return(options2));
  Http::ConnectionPool::Instance* should_be_cp2 = HttpPoolDataPeer::getPool(
      cluster_manager_->getThreadLocalCluster("cluster_1")
          ->httpConnPool(
              cluster_manager_->getThreadLocalCluster("cluster_1")->chooseHost(nullptr).host,
              ResourcePriority::Default, Http::Protocol::Http11, &context2));

  // Reusing the same options should lead to the same connection pools.
  EXPECT_EQ(cp1, should_be_cp1);
  EXPECT_EQ(cp2, should_be_cp2);
}

TEST_F(ClusterManagerImplTest, UpstreamSocketOptionsNullIsOkay) {
  createWithBasicStaticCluster();
  NiceMock<MockLoadBalancerContext> context;

  Http::ConnectionPool::MockInstance* to_create =
      new NiceMock<Http::ConnectionPool::MockInstance>();
  Network::Socket::OptionsSharedPtr options_to_return = nullptr;

  EXPECT_CALL(context, upstreamSocketOptions()).WillOnce(Return(options_to_return));
  EXPECT_CALL(factory_, allocateConnPool_(_, _, _, _, _, _, _)).WillOnce(Return(to_create));

  auto opt_cp =
      cluster_manager_->getThreadLocalCluster("cluster_1")
          ->httpConnPool(
              cluster_manager_->getThreadLocalCluster("cluster_1")->chooseHost(nullptr).host,
              ResourcePriority::Default, Http::Protocol::Http11, &context);
  EXPECT_TRUE(opt_cp.has_value());
}

TEST_F(ClusterManagerImplTest, HttpPoolDataForwardsCallsToConnectionPool) {
  createWithBasicStaticCluster();
  NiceMock<MockLoadBalancerContext> context;

  Http::ConnectionPool::MockInstance* pool_mock = new Http::ConnectionPool::MockInstance();
  Network::Socket::OptionsSharedPtr options_to_return = nullptr;

  EXPECT_CALL(factory_, allocateConnPool_(_, _, _, _, _, _, _)).WillOnce(Return(pool_mock));
  EXPECT_CALL(*pool_mock, addIdleCallback(_));

  auto opt_cp =
      cluster_manager_->getThreadLocalCluster("cluster_1")
          ->httpConnPool(
              cluster_manager_->getThreadLocalCluster("cluster_1")->chooseHost(nullptr).host,
              ResourcePriority::Default, Http::Protocol::Http11, &context);
  ASSERT_TRUE(opt_cp.has_value());

  EXPECT_CALL(*pool_mock, hasActiveConnections()).WillOnce(Return(true));
  opt_cp.value().hasActiveConnections();

  EXPECT_CALL(*pool_mock, openIdleConnection())
      .WillOnce(Return(Http::ConnectionPool::OpenIdleConnectionResult::Opened))
      .WillOnce(Return(Http::ConnectionPool::OpenIdleConnectionResult::Overflow));
  EXPECT_EQ(Http::ConnectionPool::OpenIdleConnectionResult::Opened,
            opt_cp.value().openIdleConnection());
  EXPECT_EQ(Http::ConnectionPool::OpenIdleConnectionResult::Overflow,
            opt_cp.value().openIdleConnection());

  ConnectionPool::Instance::IdleCb drained_cb = []() {};
  EXPECT_CALL(*pool_mock, addIdleCallback(_));
  opt_cp.value().addIdleCallback(drained_cb);

  EXPECT_CALL(*pool_mock, drainConnections(ConnectionPool::DrainBehavior::DrainAndDelete));
  opt_cp.value().drainConnections(ConnectionPool::DrainBehavior::DrainAndDelete);
}

TEST_F(ClusterManagerImplTest, DrainConnectionsByPredicate) {
  createWithBasicStaticCluster();
  NiceMock<MockLoadBalancerContext> context;

  auto* http_pool_mock = new Http::ConnectionPool::MockInstance();
  EXPECT_CALL(factory_, allocateConnPool_(_, _, _, _, _, _, _)).WillOnce(Return(http_pool_mock));
  EXPECT_CALL(*http_pool_mock, addIdleCallback(_));

  auto opt_http_cp =
      cluster_manager_->getThreadLocalCluster("cluster_1")
          ->httpConnPool(
              cluster_manager_->getThreadLocalCluster("cluster_1")->chooseHost(nullptr).host,
              ResourcePriority::Default, Http::Protocol::Http11, &context);
  ASSERT_TRUE(opt_http_cp.has_value());

  auto* tcp_pool_mock = new Tcp::ConnectionPool::MockInstance();
  EXPECT_CALL(factory_, allocateTcpConnPool_(_)).WillOnce(Return(tcp_pool_mock));
  EXPECT_CALL(*tcp_pool_mock, addIdleCallback(_));

  auto opt_tcp_cp =
      cluster_manager_->getThreadLocalCluster("cluster_1")
          ->tcpConnPool(
              cluster_manager_->getThreadLocalCluster("cluster_1")->chooseHost(nullptr).host,
              ResourcePriority::Default, &context);
  auto mock_option = std::make_shared<Network::MockSocketOption>();
  auto given_option = std::make_shared<Network::MockSocketOption>();
  auto pool_options = std::make_shared<Network::ConnectionSocket::Options>();
  pool_options->push_back(mock_option);

  http_pool_mock->socket_options_ = pool_options;
  tcp_pool_mock->socket_options_ = pool_options;
  EXPECT_CALL(*http_pool_mock, socketOptions())
      .WillRepeatedly(ReturnRef(http_pool_mock->socket_options_));
  EXPECT_CALL(*tcp_pool_mock, socketOptions())
      .WillRepeatedly(ReturnRef(tcp_pool_mock->socket_options_));

  // First verify predicate matching given_option (not in pool) does not drain
  cluster_manager_->drainOrCloseConnPools(
      [given_option](ConnectionPool::Instance& pool) {
        return pool.socketOptions() != nullptr &&
               std::find(pool.socketOptions()->begin(), pool.socketOptions()->end(),
                         given_option) != pool.socketOptions()->end();
      },
      ConnectionPool::DrainBehavior::DrainExistingConnections);

  // Next verify predicate matching mock_option (in pool) drains both pools
  EXPECT_CALL(*http_pool_mock,
              drainConnections(ConnectionPool::DrainBehavior::DrainExistingConnections));
  EXPECT_CALL(*tcp_pool_mock,
              drainConnections(ConnectionPool::DrainBehavior::DrainExistingConnections));

  cluster_manager_->drainOrCloseConnPools(
      [mock_option](ConnectionPool::Instance& pool) {
        return pool.socketOptions() != nullptr &&
               std::find(pool.socketOptions()->begin(), pool.socketOptions()->end(), mock_option) !=
                   pool.socketOptions()->end();
      },
      ConnectionPool::DrainBehavior::DrainExistingConnections);
}

class TestUpstreamNetworkFilter : public Network::WriteFilter {
public:
  Network::FilterStatus onWrite(Buffer::Instance&, bool) override {
    return Network::FilterStatus::Continue;
  }
};

class TestUpstreamNetworkFilterConfigFactory
    : public Server::Configuration::NamedUpstreamNetworkFilterConfigFactory {
public:
  Network::FilterFactoryCb
  createFilterFactoryFromProto(const Protobuf::Message&,
                               Server::Configuration::UpstreamFactoryContext&) override {
    return [](Network::FilterManager& filter_manager) -> void {
      filter_manager.addWriteFilter(std::make_shared<TestUpstreamNetworkFilter>());
    };
  }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    // Using Struct instead of a custom per-filter empty config proto
    // This is only allowed in tests.
    return std::make_unique<Envoy::Protobuf::Struct>();
  }
  std::string name() const override { return "envoy.test.filter"; }
};

// Verify that configured upstream network filters are added to client connections.
TEST_F(ClusterManagerImplTest, AddUpstreamFilters) {
  TestUpstreamNetworkFilterConfigFactory factory;
  Registry::InjectFactory<Server::Configuration::NamedUpstreamNetworkFilterConfigFactory> registry(
      factory);
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      connect_timeout: 0.250s
      lb_policy: ROUND_ROBIN
      type: STATIC
      load_assignment:
        cluster_name: cluster_1
        endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11001
      filters:
      - name: envoy.test.filter
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
  )EOF";

  create(parseBootstrapFromV3Yaml(yaml));
  Network::MockClientConnection* connection = new NiceMock<Network::MockClientConnection>();
  EXPECT_CALL(*connection, addReadFilter(_)).Times(0);
  EXPECT_CALL(*connection, addWriteFilter(_));
  EXPECT_CALL(*connection, addFilter(_)).Times(0);
  EXPECT_CALL(factory_.tls_.dispatcher_, createClientConnection_(_, _, _, _))
      .WillOnce(Return(connection));
  auto conn_data = cluster_manager_->getThreadLocalCluster("cluster_1")->tcpConn(nullptr);
  EXPECT_EQ(connection, conn_data.connection_.get());
  factory_.tls_.shutdownThread();
}

class ClusterManagerInitHelperTest : public testing::Test {
public:
  MOCK_METHOD(void, onClusterInit, (ClusterManagerCluster & cluster));

  NiceMock<Config::MockXdsManager> xds_manager_;
  ClusterManagerInitHelper init_helper_{xds_manager_, [this](ClusterManagerCluster& cluster) {
                                          onClusterInit(cluster);
                                          return absl::OkStatus();
                                        }};
};

class MockClusterManagerCluster : public ClusterManagerCluster {
public:
  MockClusterManagerCluster() { ON_CALL(*this, cluster()).WillByDefault(ReturnRef(cluster_)); }

  MOCK_METHOD(Cluster&, cluster, ());
  MOCK_METHOD(LoadBalancerFactorySharedPtr, loadBalancerFactory, ());
  bool addedOrUpdated() override { return added_or_updated_; }
  void setAddedOrUpdated() override {
    ASSERT(!added_or_updated_);
    added_or_updated_ = true;
  }
  bool requiredForAds() const override { return required_for_ads_; }

  NiceMock<MockClusterMockPrioritySet> cluster_;
  bool added_or_updated_{};
  bool required_for_ads_{};
};

TEST_F(ClusterManagerInitHelperTest, ImmediateInitialize) {
  InSequence s;

  NiceMock<MockClusterManagerCluster> cluster1;
  ON_CALL(cluster1.cluster_, initializePhase())
      .WillByDefault(Return(Cluster::InitializePhase::Primary));
  EXPECT_CALL(cluster1.cluster_, initialize(_));
  init_helper_.addCluster(cluster1);
  EXPECT_CALL(*this, onClusterInit(Ref(cluster1)));
  cluster1.cluster_.initialize_callback_();

  init_helper_.onStaticLoadComplete();
  init_helper_.startInitializingSecondaryClusters();

  ReadyWatcher cm_initialized;
  EXPECT_CALL(cm_initialized, ready());
  init_helper_.setInitializedCb([&]() -> void { cm_initialized.ready(); });
}

TEST_F(ClusterManagerInitHelperTest, StaticSdsInitialize) {
  InSequence s;

  NiceMock<MockClusterManagerCluster> sds;
  ON_CALL(sds.cluster_, initializePhase()).WillByDefault(Return(Cluster::InitializePhase::Primary));
  EXPECT_CALL(sds.cluster_, initialize(_));
  init_helper_.addCluster(sds);
  EXPECT_CALL(*this, onClusterInit(Ref(sds)));
  sds.cluster_.initialize_callback_();

  NiceMock<MockClusterManagerCluster> cluster1;
  ON_CALL(cluster1.cluster_, initializePhase())
      .WillByDefault(Return(Cluster::InitializePhase::Secondary));
  init_helper_.addCluster(cluster1);

  init_helper_.onStaticLoadComplete();

  EXPECT_CALL(cluster1.cluster_, initialize(_));
  init_helper_.startInitializingSecondaryClusters();

  ReadyWatcher cm_initialized;
  init_helper_.setInitializedCb([&]() -> void { cm_initialized.ready(); });

  EXPECT_CALL(*this, onClusterInit(Ref(cluster1)));
  EXPECT_CALL(cm_initialized, ready());
  cluster1.cluster_.initialize_callback_();
}

// Verify that primary cluster can be updated in warming state.
TEST_F(ClusterManagerInitHelperTest, TestUpdateWarming) {
  InSequence s;

  auto sds = std::make_unique<NiceMock<MockClusterManagerCluster>>();
  ON_CALL(sds->cluster_, initializePhase())
      .WillByDefault(Return(Cluster::InitializePhase::Primary));
  EXPECT_CALL(sds->cluster_, initialize(_));
  init_helper_.addCluster(*sds);
  init_helper_.onStaticLoadComplete();

  NiceMock<MockClusterManagerCluster> updated_sds;
  ON_CALL(updated_sds.cluster_, initializePhase())
      .WillByDefault(Return(Cluster::InitializePhase::Primary));
  EXPECT_CALL(updated_sds.cluster_, initialize(_));
  init_helper_.addCluster(updated_sds);

  // The override cluster is added. Manually drop the previous cluster. In production flow this is
  // achieved by ClusterManagerImpl.
  sds.reset();

  ReadyWatcher primary_initialized;
  init_helper_.setPrimaryClustersInitializedCb([&]() -> void { primary_initialized.ready(); });

  EXPECT_CALL(*this, onClusterInit(Ref(updated_sds)));
  EXPECT_CALL(primary_initialized, ready());
  updated_sds.cluster_.initialize_callback_();
}

TEST_F(ClusterManagerInitHelperTest, UpdateAlreadyInitialized) {
  InSequence s;

  ReadyWatcher primary_clusters_initialized;
  init_helper_.setPrimaryClustersInitializedCb(
      [&]() -> void { primary_clusters_initialized.ready(); });
  ReadyWatcher cm_initialized;
  init_helper_.setInitializedCb([&]() -> void { cm_initialized.ready(); });

  NiceMock<MockClusterManagerCluster> cluster1;
  ON_CALL(cluster1.cluster_, initializePhase())
      .WillByDefault(Return(Cluster::InitializePhase::Primary));
  EXPECT_CALL(cluster1.cluster_, initialize(_));
  init_helper_.addCluster(cluster1);

  NiceMock<MockClusterManagerCluster> cluster2;
  ON_CALL(cluster2.cluster_, initializePhase())
      .WillByDefault(Return(Cluster::InitializePhase::Primary));
  EXPECT_CALL(cluster2.cluster_, initialize(_));
  init_helper_.addCluster(cluster2);

  init_helper_.onStaticLoadComplete();

  EXPECT_CALL(*this, onClusterInit(Ref(cluster1)));
  cluster1.cluster_.initialize_callback_();
  init_helper_.removeCluster(cluster1);

  EXPECT_CALL(*this, onClusterInit(Ref(cluster2)));
  EXPECT_CALL(primary_clusters_initialized, ready());
  cluster2.cluster_.initialize_callback_();

  EXPECT_CALL(cm_initialized, ready());
  init_helper_.startInitializingSecondaryClusters();
}

TEST_F(ClusterManagerInitHelperTest, RemoveUnknown) {
  InSequence s;

  NiceMock<MockClusterManagerCluster> cluster;
  init_helper_.removeCluster(cluster);
}

// If secondary clusters initialization triggered outside of CdsApiImpl::onConfigUpdate()'s
// callback flows, sending ClusterLoadAssignment should not be paused before calling
// ClusterManagerInitHelper::maybeFinishInitialize(). This case tests that
// ClusterLoadAssignment request is paused and resumed properly.
TEST_F(ClusterManagerInitHelperTest, InitSecondaryWithoutEdsPaused) {
  InSequence s;

  ReadyWatcher primary_clusters_initialized;
  init_helper_.setPrimaryClustersInitializedCb(
      [&]() -> void { primary_clusters_initialized.ready(); });
  ReadyWatcher cm_initialized;
  init_helper_.setInitializedCb([&]() -> void { cm_initialized.ready(); });

  NiceMock<MockClusterManagerCluster> cluster1;
  ON_CALL(cluster1.cluster_, initializePhase())
      .WillByDefault(Return(Cluster::InitializePhase::Secondary));
  init_helper_.addCluster(cluster1);

  EXPECT_CALL(primary_clusters_initialized, ready());
  init_helper_.onStaticLoadComplete();
  EXPECT_CALL(cluster1.cluster_, initialize(_));
  init_helper_.startInitializingSecondaryClusters();

  EXPECT_CALL(*this, onClusterInit(Ref(cluster1)));
  EXPECT_CALL(cm_initialized, ready());
  cluster1.cluster_.initialize_callback_();
}

// If secondary clusters initialization triggered inside of CdsApiImpl::onConfigUpdate()'s
// callback flows, that's, the CDS response didn't have any primary cluster, sending
// ClusterLoadAssignment should be already paused by CdsApiImpl::onConfigUpdate().
// This case tests that ClusterLoadAssignment request isn't paused again.
TEST_F(ClusterManagerInitHelperTest, InitSecondaryWithEdsPaused) {
  InSequence s;

  ReadyWatcher primary_clusters_initialized;
  init_helper_.setPrimaryClustersInitializedCb(
      [&]() -> void { primary_clusters_initialized.ready(); });
  ReadyWatcher cm_initialized;
  init_helper_.setInitializedCb([&]() -> void { cm_initialized.ready(); });

  NiceMock<MockClusterManagerCluster> cluster1;
  ON_CALL(cluster1.cluster_, initializePhase())
      .WillByDefault(Return(Cluster::InitializePhase::Secondary));
  init_helper_.addCluster(cluster1);

  EXPECT_CALL(primary_clusters_initialized, ready());
  init_helper_.onStaticLoadComplete();

  EXPECT_CALL(cluster1.cluster_, initialize(_));
  init_helper_.startInitializingSecondaryClusters();

  EXPECT_CALL(*this, onClusterInit(Ref(cluster1)));
  EXPECT_CALL(cm_initialized, ready());
  cluster1.cluster_.initialize_callback_();
}

TEST_F(ClusterManagerInitHelperTest, AddSecondaryAfterSecondaryInit) {
  InSequence s;

  ReadyWatcher primary_clusters_initialized;
  init_helper_.setPrimaryClustersInitializedCb(
      [&]() -> void { primary_clusters_initialized.ready(); });
  ReadyWatcher cm_initialized;
  init_helper_.setInitializedCb([&]() -> void { cm_initialized.ready(); });

  NiceMock<MockClusterManagerCluster> cluster1;
  ON_CALL(cluster1.cluster_, initializePhase())
      .WillByDefault(Return(Cluster::InitializePhase::Primary));
  EXPECT_CALL(cluster1.cluster_, initialize(_));
  init_helper_.addCluster(cluster1);

  NiceMock<MockClusterManagerCluster> cluster2;
  cluster2.cluster_.info_->name_ = "cluster2";
  ON_CALL(cluster2.cluster_, initializePhase())
      .WillByDefault(Return(Cluster::InitializePhase::Secondary));
  init_helper_.addCluster(cluster2);

  init_helper_.onStaticLoadComplete();

  EXPECT_CALL(*this, onClusterInit(Ref(cluster1)));
  EXPECT_CALL(primary_clusters_initialized, ready());
  EXPECT_CALL(cluster2.cluster_, initialize(_));
  cluster1.cluster_.initialize_callback_();
  init_helper_.startInitializingSecondaryClusters();

  NiceMock<MockClusterManagerCluster> cluster3;
  cluster3.cluster_.info_->name_ = "cluster3";

  ON_CALL(cluster3.cluster_, initializePhase())
      .WillByDefault(Return(Cluster::InitializePhase::Secondary));
  EXPECT_CALL(cluster3.cluster_, initialize(_));
  init_helper_.addCluster(cluster3);

  EXPECT_CALL(*this, onClusterInit(Ref(cluster3)));
  cluster3.cluster_.initialize_callback_();
  EXPECT_CALL(*this, onClusterInit(Ref(cluster2)));
  EXPECT_CALL(cm_initialized, ready());
  cluster2.cluster_.initialize_callback_();
}

// Tests the scenario encountered in Issue 903: The cluster was removed from
// the secondary init list while traversing the list.
TEST_F(ClusterManagerInitHelperTest, RemoveClusterWithinInitLoop) {
  InSequence s;
  NiceMock<MockClusterManagerCluster> cluster;
  ON_CALL(cluster.cluster_, initializePhase())
      .WillByDefault(Return(Cluster::InitializePhase::Secondary));
  init_helper_.addCluster(cluster);

  // onStaticLoadComplete() must not initialize secondary clusters
  init_helper_.onStaticLoadComplete();

  // Set up the scenario seen in Issue 903 where initialize() ultimately results
  // in the removeCluster() call. In the real bug this was a long and complex call
  // chain.
  EXPECT_CALL(cluster.cluster_, initialize(_)).WillOnce([&](std::function<void()>) -> void {
    init_helper_.removeCluster(cluster);
  });

  // Now call initializeSecondaryClusters which will exercise maybeFinishInitialize()
  // which calls initialize() on the members of the secondary init list.
  init_helper_.startInitializingSecondaryClusters();
}

TEST_F(ClusterManagerImplTest, InvalidPriorityLocalClusterNameStatic) {
  std::string yaml = R"EOF(
static_resources:
  clusters:
  - name: new_cluster
    connect_timeout: 4s
    type: STATIC
    load_assignment:
      cluster_name: "domains"
      endpoints:
        - priority: 10
          lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.2
                  port_value: 11001
cluster_manager:
  local_cluster_name: new_cluster
)EOF";

  EXPECT_THROW_WITH_MESSAGE(create(parseBootstrapFromV3Yaml(yaml)), EnvoyException,
                            "Unexpected non-zero priority for local cluster 'new_cluster'.");
}

TEST_F(ClusterManagerImplTest, InvalidPriorityLocalClusterNameStrictDns) {
  std::string yaml = R"EOF(
static_resources:
  clusters:
  - name: new_cluster
    connect_timeout: 4s
    type: STRICT_DNS
    load_assignment:
      cluster_name: "domains"
      endpoints:
        - priority: 10
          lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.2
                  port_value: 11001
cluster_manager:
  local_cluster_name: new_cluster
)EOF";

  EXPECT_THROW_WITH_MESSAGE(create(parseBootstrapFromV3Yaml(yaml)), EnvoyException,
                            "Unexpected non-zero priority for local cluster 'new_cluster'.");
}

TEST_F(ClusterManagerImplTest, InvalidPriorityLocalClusterNameLogicalDns) {
  std::string yaml = R"EOF(
static_resources:
  clusters:
  - name: new_cluster
    connect_timeout: 4s
    type: LOGICAL_DNS
    load_assignment:
      cluster_name: "domains"
      endpoints:
        - priority: 10
          lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.2
                  port_value: 11001
cluster_manager:
  local_cluster_name: new_cluster
)EOF";

  // The priority for LOGICAL_DNS endpoints are written, so we just verify that there is only a
  // single priority even if the endpoint was configured to be priority 10.
  create(parseBootstrapFromV3Yaml(yaml));
  const auto cluster = cluster_manager_->getThreadLocalCluster("new_cluster");
  EXPECT_EQ(1, cluster->prioritySet().hostSetsPerPriority().size());
}

TEST_F(ClusterManagerImplTest, ConnectionPoolPerDownstreamConnection) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      connect_timeout: 0.250s
      lb_policy: ROUND_ROBIN
      type: STATIC
      connection_pool_per_downstream_connection: true
      load_assignment:
        cluster_name: cluster_1
        endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11001
  )EOF";
  create(parseBootstrapFromV3Yaml(yaml));
  NiceMock<MockLoadBalancerContext> lb_context;
  NiceMock<Network::MockConnection> downstream_connection;
  Network::Socket::OptionsSharedPtr options_to_return = nullptr;
  ON_CALL(lb_context, downstreamConnection()).WillByDefault(Return(&downstream_connection));
  ON_CALL(downstream_connection, socketOptions()).WillByDefault(ReturnRef(options_to_return));

  std::vector<Http::ConnectionPool::MockInstance*> conn_pool_vector;
  for (size_t i = 0; i < 3; ++i) {
    conn_pool_vector.push_back(new Http::ConnectionPool::MockInstance());
    EXPECT_CALL(*conn_pool_vector.back(), addIdleCallback(_));
    EXPECT_CALL(factory_, allocateConnPool_(_, _, _, _, _, _, _))
        .WillOnce(Return(conn_pool_vector.back()));
    EXPECT_CALL(downstream_connection, hashKey).WillOnce([i](std::vector<uint8_t>& hash_key) {
      hash_key.push_back(i);
    });
    EXPECT_EQ(
        conn_pool_vector.back(),
        HttpPoolDataPeer::getPool(
            cluster_manager_->getThreadLocalCluster("cluster_1")
                ->httpConnPool(
                    cluster_manager_->getThreadLocalCluster("cluster_1")->chooseHost(nullptr).host,
                    ResourcePriority::Default, Http::Protocol::Http11, &lb_context)));
  }

  // Check that the first entry is still in the pool map
  EXPECT_CALL(downstream_connection, hashKey).WillOnce([](std::vector<uint8_t>& hash_key) {
    hash_key.push_back(0);
  });
  EXPECT_EQ(
      conn_pool_vector.front(),
      HttpPoolDataPeer::getPool(
          cluster_manager_->getThreadLocalCluster("cluster_1")
              ->httpConnPool(
                  cluster_manager_->getThreadLocalCluster("cluster_1")->chooseHost(nullptr).host,
                  ResourcePriority::Default, Http::Protocol::Http11, &lb_context)));
}

#ifdef ENVOY_ENABLE_QUIC
TEST_F(ClusterManagerImplTest, PassDownNetworkObserverRegistryToConnectionPool) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      connect_timeout: 0.250s
      lb_policy: ROUND_ROBIN
      type: STATIC
      connection_pool_per_downstream_connection: true
      load_assignment:
        cluster_name: cluster_1
        endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11001
  )EOF";
  create(parseBootstrapFromV3Yaml(yaml));
  auto cluster1 = cluster_manager_->getThreadLocalCluster("cluster_1");

  const std::string cluster_api = R"EOF(
    name: added_via_api
    connect_timeout: 0.250s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      cluster_name: added_via_api
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11001
  )EOF";
  // Add static cluster via api and check that addresses list is empty.
  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(parseClusterFromV3Yaml(cluster_api), "v1"));
  auto cluster_added_via_api = cluster_manager_->getThreadLocalCluster("added_via_api");

  Quic::TestEnvoyQuicNetworkObserverRegistryFactory registry_factory;
  cluster_manager_->createNetworkObserverRegistries(registry_factory);

  NiceMock<MockLoadBalancerContext> lb_context;
  NiceMock<Network::MockConnection> downstream_connection;
  Network::Socket::OptionsSharedPtr options_to_return = nullptr;
  ON_CALL(lb_context, downstreamConnection()).WillByDefault(Return(&downstream_connection));
  ON_CALL(downstream_connection, socketOptions()).WillByDefault(ReturnRef(options_to_return));

  auto* pool = new Http::ConnectionPool::MockInstance();
  Quic::EnvoyQuicNetworkObserverRegistry* created_registry = nullptr;
  EXPECT_CALL(*pool, addIdleCallback(_));
  EXPECT_CALL(factory_, allocateConnPool_(_, _, _, _, _, _, _))
      .WillOnce(testing::WithArg<5>(
          [pool, created_registry_ptr = &created_registry](
              OptRef<Quic::EnvoyQuicNetworkObserverRegistry> network_observer_registry) {
            EXPECT_TRUE(network_observer_registry.has_value());
            *created_registry_ptr = network_observer_registry.ptr();
            return pool;
          }));
  EXPECT_CALL(downstream_connection, hashKey).WillOnce([](std::vector<uint8_t>& hash_key) {
    hash_key.push_back(0);
  });
  EXPECT_EQ(pool,
            HttpPoolDataPeer::getPool(cluster1->httpConnPool(
                cluster_manager_->getThreadLocalCluster("added_via_api")->chooseHost(nullptr).host,
                ResourcePriority::Default, Http::Protocol::Http11, &lb_context)));

  pool = new Http::ConnectionPool::MockInstance();
  EXPECT_CALL(*pool, addIdleCallback(_));
  EXPECT_CALL(factory_, allocateConnPool_(_, _, _, _, _, _, _))
      .WillOnce(testing::WithArg<5>(
          [pool, created_registry](
              OptRef<Quic::EnvoyQuicNetworkObserverRegistry> network_observer_registry) {
            EXPECT_TRUE(network_observer_registry.has_value());
            EXPECT_EQ(created_registry, network_observer_registry.ptr());
            return pool;
          }));
  EXPECT_EQ(pool,
            HttpPoolDataPeer::getPool(cluster_added_via_api->httpConnPool(
                cluster_manager_->getThreadLocalCluster("added_via_api")->chooseHost(nullptr).host,
                ResourcePriority::Default, Http::Protocol::Http11, &lb_context)));
}

#endif

TEST_F(ClusterManagerImplTest, ConnectionPoolPerDownstreamConnection_tcp) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: cluster_1
      connect_timeout: 0.250s
      lb_policy: ROUND_ROBIN
      type: STATIC
      connection_pool_per_downstream_connection: true
      load_assignment:
        cluster_name: cluster_1
        endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11001
  )EOF";
  create(parseBootstrapFromV3Yaml(yaml));
  NiceMock<MockLoadBalancerContext> lb_context;
  NiceMock<Network::MockConnection> downstream_connection;
  Network::Socket::OptionsSharedPtr options_to_return = nullptr;
  ON_CALL(lb_context, downstreamConnection()).WillByDefault(Return(&downstream_connection));
  ON_CALL(downstream_connection, socketOptions()).WillByDefault(ReturnRef(options_to_return));

  std::vector<Tcp::ConnectionPool::MockInstance*> conn_pool_vector;
  for (size_t i = 0; i < 3; ++i) {
    conn_pool_vector.push_back(new Tcp::ConnectionPool::MockInstance());
    EXPECT_CALL(*conn_pool_vector.back(), addIdleCallback(_));
    EXPECT_CALL(factory_, allocateTcpConnPool_(_)).WillOnce(Return(conn_pool_vector.back()));
    EXPECT_CALL(downstream_connection, hashKey).WillOnce([i](std::vector<uint8_t>& hash_key) {
      hash_key.push_back(i);
    });
    EXPECT_EQ(conn_pool_vector.back(),
              TcpPoolDataPeer::getPool(cluster_manager_->getThreadLocalCluster("cluster_1")
                                           ->tcpConnPool(ResourcePriority::Default, &lb_context)));
  }

  // Check that the first entry is still in the pool map
  EXPECT_CALL(downstream_connection, hashKey).WillOnce([](std::vector<uint8_t>& hash_key) {
    hash_key.push_back(0);
  });
  EXPECT_EQ(conn_pool_vector.front(),
            TcpPoolDataPeer::getPool(cluster_manager_->getThreadLocalCluster("cluster_1")
                                         ->tcpConnPool(ResourcePriority::Default, &lb_context)));
}

TEST_F(ClusterManagerImplTest, CheckAddressesList) {
  const std::string bootstrap = R"EOF(
  static_resources:
    clusters:
    - name: cluster_0
      connect_timeout: 0.250s
      type: STATIC
      lb_policy: ROUND_ROBIN
      load_assignment:
        cluster_name: cluster_0
        endpoints:
        - lb_endpoints:
          - endpoint:
              additionalAddresses:
              - address:
                  socketAddress:
                    address: ::1
                    portValue: 11001
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11001
  )EOF";
  create(parseBootstrapFromV3Yaml(bootstrap));
  // Verify address list for static cluster in bootstrap.
  auto cluster = cluster_manager_->getThreadLocalCluster("cluster_0");
  auto hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
  ASSERT_NE(hosts[0]->addressListOrNull(), nullptr);
  ASSERT_EQ(hosts[0]->addressListOrNull()->size(), 2);

  const std::string cluster_api = R"EOF(
    name: added_via_api
    connect_timeout: 0.250s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      cluster_name: added_via_api
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11001
  )EOF";
  const std::string cluster_api_update = R"EOF(
    name: added_via_api
    connect_timeout: 0.250s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      cluster_name: added_via_api
      endpoints:
      - lb_endpoints:
        - endpoint:
            additionalAddresses:
              - address:
                  socketAddress:
                    address: ::1
                    portValue: 11001
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11001
  )EOF";
  // Add static cluster via api and check that addresses list is empty.
  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(parseClusterFromV3Yaml(cluster_api), "v1"));
  cluster = cluster_manager_->getThreadLocalCluster("added_via_api");
  hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
  ASSERT_EQ(hosts[0]->addressListOrNull(), nullptr);
  // Update cluster to have additional addresses and check that address list is not empty anymore.
  EXPECT_TRUE(
      *cluster_manager_->addOrUpdateCluster(parseClusterFromV3Yaml(cluster_api_update), "v2"));
  cluster = cluster_manager_->getThreadLocalCluster("added_via_api");
  hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
  ASSERT_NE(hosts[0]->addressListOrNull(), nullptr);
  ASSERT_EQ(hosts[0]->addressListOrNull()->size(), 2);
}

TEST_F(ClusterManagerImplTest, AllowNonIpAdditionalAddresses) {
  const std::string bootstrap = R"EOF(
  static_resources:
    clusters:
    - name: cluster_0
      connect_timeout: 0.250s
      type: STATIC
      lb_policy: ROUND_ROBIN
      load_assignment:
        cluster_name: cluster_0
        endpoints:
        - lb_endpoints:
          - endpoint:
              additionalAddresses:
              - address:
                  envoyInternalAddress:
                   server_listener_name: internal_address
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11001
  )EOF";
  create(parseBootstrapFromV3Yaml(bootstrap));

  const auto& cluster = cluster_manager_->getThreadLocalCluster("cluster_0");
  const auto& hosts = cluster->prioritySet().hostSetsPerPriority()[0]->hosts();
  EXPECT_EQ(hosts[0]->addressListOrNull()->size(), 2);
  EXPECT_EQ((*hosts[0]->addressListOrNull())[0]->asString(), "127.0.0.1:11001");
  EXPECT_EQ((*hosts[0]->addressListOrNull())[1]->asString(), "envoy://internal_address/");
}

TEST_F(ClusterManagerImplTest, CheckActiveStaticCluster) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: good
      connect_timeout: 0.250s
      lb_policy: ROUND_ROBIN
      type: STATIC
      load_assignment:
        cluster_name: good
        endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11001
  )EOF";
  create(parseBootstrapFromV3Yaml(yaml));
  const std::string added_via_api_yaml = R"EOF(
    name: added_via_api
    connect_timeout: 0.250s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      cluster_name: added_via_api
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11001
  )EOF";
  EXPECT_TRUE(
      *cluster_manager_->addOrUpdateCluster(parseClusterFromV3Yaml(added_via_api_yaml), "v1"));

  EXPECT_EQ(2, cluster_manager_->clusters().active_clusters_.size());
  EXPECT_OK(cluster_manager_->checkActiveStaticCluster("good"));
  EXPECT_EQ(cluster_manager_->checkActiveStaticCluster("nonexist").message(),
            "Unknown gRPC client cluster 'nonexist'");
  EXPECT_EQ(cluster_manager_->checkActiveStaticCluster("added_via_api").message(),
            "gRPC client cluster 'added_via_api' is not static");
}

TEST_F(ClusterManagerImplTest, ClusterIgnoreRemoval) {
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: good
      connect_timeout: 0.250s
      lb_policy: ROUND_ROBIN
      type: STATIC
      load_assignment:
        cluster_name: good
        endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11001
  )EOF";
  create(parseBootstrapFromV3Yaml(yaml));
  const std::string added_via_api_yaml = R"EOF(
    name: added_via_api
    connect_timeout: 0.250s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      cluster_name: added_via_api
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11001
  )EOF";
  auto cluster = parseClusterFromV3Yaml(added_via_api_yaml);

  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(cluster, "v1", true));

  EXPECT_EQ(2, cluster_manager_->clusters().active_clusters_.size());
  EXPECT_OK(cluster_manager_->checkActiveStaticCluster("good"));

  // This should not remove the cluster as remove_ignored is set to false
  EXPECT_FALSE(cluster_manager_->removeCluster("added_via_api"));
  EXPECT_EQ(2, cluster_manager_->clusters().active_clusters_.size());

  // This should remove the cluster as remove_ignored is set to true
  EXPECT_TRUE(cluster_manager_->removeCluster("added_via_api", true));
  EXPECT_EQ(1, cluster_manager_->clusters().active_clusters_.size());
}

#ifdef WIN32
TEST_F(ClusterManagerImplTest, LocalInterfaceNameForUpstreamConnectionThrowsInWin32) {
  const std::string yaml = fmt::format(R"EOF(
 static_resources:
  clusters:
  - name: cluster_1
    connect_timeout: 0.25s
    type: STATIC
    lb_policy: ROUND_ROBIN
    upstream_connection_options:
      set_local_interface_name_on_upstream_connections: true
    load_assignment:
      cluster_name: cluster_1
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 5678
  )EOF");

  EXPECT_THROW_WITH_MESSAGE(create(parseBootstrapFromV3Yaml(yaml)), EnvoyException,
                            "set_local_interface_name_on_upstream_connections_ cannot be set to "
                            "true on Windows platforms");
}
#endif

// Helper: return a ScopedResume that flips a bool when destroyed (CDS is resumed).
Config::ScopedResume makePauseHandle(bool& resumed) {
  return std::make_unique<Cleanup>([&resumed]() { resumed = true; });
}

// A normal (no-SDS) warming cluster should acquire a CDS pause until it finishes warming.
TEST_F(ClusterManagerImplTest, WarmingClusterBlocksCdsUntilWarmed) {
  std::shared_ptr<NiceMock<Config::MockGrpcMux>> ads_mux =
      std::make_shared<NiceMock<Config::MockGrpcMux>>();
  ON_CALL(factory_.server_context_.xds_manager_, adsMux()).WillByDefault(Return(ads_mux));
  create(defaultConfig());

  bool cds_paused = false;
  bool cds_resumed = false;
  ON_CALL(factory_.server_context_.xds_manager_,
          pause(Config::getTypeUrl<envoy::config::cluster::v3::Cluster>()))
      .WillByDefault([&](const std::string&) -> Config::ScopedResume {
        cds_paused = true;
        return makePauseHandle(cds_resumed);
      });

  // A plain static cluster (no SDS) that will stay warming until we trigger the callback.
  const std::string cluster_yaml = R"EOF(
    name: warming_cluster
    connect_timeout: 0.250s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      cluster_name: warming_cluster
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11001
  )EOF";
  auto cluster_config = parseClusterFromV3Yaml(cluster_yaml);

  std::shared_ptr<MockClusterMockPrioritySet> mock_cluster =
      std::make_shared<NiceMock<MockClusterMockPrioritySet>>();
  mock_cluster->info_->name_ = "warming_cluster";
  std::function<void()> init_cb;
  EXPECT_CALL(*mock_cluster, initialize(_)).WillOnce(SaveArg<0>(&init_cb));
  EXPECT_CALL(factory_, clusterFromProto_(ProtoEq(cluster_config), _, true))
      .WillOnce(Return(std::make_pair(mock_cluster, nullptr)));

  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(cluster_config, "v1"));
  EXPECT_TRUE(cds_paused);
  EXPECT_FALSE(cds_resumed);

  // Finish warming. CDS pause should be released.
  init_cb();
  EXPECT_TRUE(cds_resumed);
}

// A cluster with wait_for_warm_on_init: false must NOT pause CDS.
TEST_F(ClusterManagerImplTest, WarmingClusterWithWaitForWarmOnInitFalseDoesNotBlockCds) {
  std::shared_ptr<NiceMock<Config::MockGrpcMux>> ads_mux =
      std::make_shared<NiceMock<Config::MockGrpcMux>>();
  ON_CALL(factory_.server_context_.xds_manager_, adsMux()).WillByDefault(Return(ads_mux));
  create(defaultConfig());

  bool cds_paused = false;
  ON_CALL(factory_.server_context_.xds_manager_,
          pause(Config::getTypeUrl<envoy::config::cluster::v3::Cluster>()))
      .WillByDefault([&](const std::string&) -> Config::ScopedResume {
        cds_paused = true;
        return std::make_unique<Cleanup>([]() {});
      });

  const std::string cluster_yaml = R"EOF(
    name: no_wait_cluster
    connect_timeout: 0.250s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      cluster_name: no_wait_cluster
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11001
  )EOF";
  auto cluster_config = parseClusterFromV3Yaml(cluster_yaml);
  std::shared_ptr<MockClusterMockPrioritySet> mock_cluster =
      std::make_shared<NiceMock<MockClusterMockPrioritySet>>();
  mock_cluster->info_->name_ = cluster_config.name();
  ON_CALL(*mock_cluster->info_, waitForWarmOnInit()).WillByDefault(Return(false));
  EXPECT_CALL(*mock_cluster, initialize(_));
  EXPECT_CALL(factory_, clusterFromProto_(ProtoEq(cluster_config), _, true))
      .WillOnce(Return(std::make_pair(mock_cluster, nullptr)));

  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(cluster_config, "v1"));
  EXPECT_FALSE(cds_paused);
}

// When one cluster has wait_for_warm_on_init: false and another is warming normally,
// the normal cluster should still be able to pause and then unblock CDS independently.
TEST_F(ClusterManagerImplTest,
       WaitForWarmOnInitFalseClusterDoesNotBlockCdsForOtherWarmingClusters) {
  std::shared_ptr<NiceMock<Config::MockGrpcMux>> ads_mux =
      std::make_shared<NiceMock<Config::MockGrpcMux>>();
  ON_CALL(factory_.server_context_.xds_manager_, adsMux()).WillByDefault(Return(ads_mux));

  create(defaultConfig());

  bool cds_paused = false;
  bool cds_resumed = false;
  ON_CALL(factory_.server_context_.xds_manager_,
          pause(Config::getTypeUrl<envoy::config::cluster::v3::Cluster>()))
      .WillByDefault([&](const std::string&) -> Config::ScopedResume {
        cds_paused = true;
        return makePauseHandle(cds_resumed);
      });

  // Cluster A: wait_for_warm_on_init: false — should not block CDS.
  const std::string no_wait_cluster_yaml = R"EOF(
    name: no_wait_cluster
    connect_timeout: 0.250s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      cluster_name: no_wait_cluster
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11001
  )EOF";
  auto no_wait_config = parseClusterFromV3Yaml(no_wait_cluster_yaml);
  std::shared_ptr<MockClusterMockPrioritySet> no_wait_cluster =
      std::make_shared<NiceMock<MockClusterMockPrioritySet>>();
  no_wait_cluster->info_->name_ = "no_wait_cluster";
  ON_CALL(*no_wait_cluster->info_, waitForWarmOnInit()).WillByDefault(Return(false));
  EXPECT_CALL(*no_wait_cluster, initialize(_)); // never resolves
  EXPECT_CALL(factory_, clusterFromProto_(ProtoEq(no_wait_config), _, true))
      .WillOnce(Return(std::make_pair(no_wait_cluster, nullptr)));

  // Cluster B: normal warming cluster.
  const std::string normal_cluster_yaml = R"EOF(
    name: normal_cluster
    connect_timeout: 0.250s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      cluster_name: normal_cluster
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11002
  )EOF";
  auto normal_config = parseClusterFromV3Yaml(normal_cluster_yaml);
  std::shared_ptr<MockClusterMockPrioritySet> normal_cluster =
      std::make_shared<NiceMock<MockClusterMockPrioritySet>>();
  normal_cluster->info_->name_ = "normal_cluster";
  std::function<void()> normal_init_cb;
  EXPECT_CALL(*normal_cluster, initialize(_)).WillOnce(SaveArg<0>(&normal_init_cb));
  EXPECT_CALL(factory_, clusterFromProto_(ProtoEq(normal_config), _, true))
      .WillOnce(Return(std::make_pair(normal_cluster, nullptr)));

  // Add no-wait cluster first. CDS must not be paused for it.
  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(no_wait_config, "v1"));
  EXPECT_FALSE(cds_paused);
  EXPECT_FALSE(cds_resumed);

  // Add normal cluster, now CDS should be paused.
  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(normal_config, "v1"));
  EXPECT_TRUE(cds_paused);
  EXPECT_FALSE(cds_resumed);

  // Normal cluster finishes warming. CDS should resume even though no_wait_cluster is still
  // warming.
  normal_init_cb();
  EXPECT_TRUE(cds_resumed);
}

// A cluster with wait_for_warm_on_init not set (default true) should block CDS.
TEST_F(ClusterManagerImplTest, WarmingClusterWithDefaultWaitForWarmOnInitBlocksCds) {
  std::shared_ptr<NiceMock<Config::MockGrpcMux>> ads_mux =
      std::make_shared<NiceMock<Config::MockGrpcMux>>();
  ON_CALL(factory_.server_context_.xds_manager_, adsMux()).WillByDefault(Return(ads_mux));
  create(defaultConfig());

  bool cds_paused = false;
  ON_CALL(factory_.server_context_.xds_manager_,
          pause(Config::getTypeUrl<envoy::config::cluster::v3::Cluster>()))
      .WillByDefault([&](const std::string&) -> Config::ScopedResume {
        cds_paused = true;
        return std::make_unique<Cleanup>([]() {});
      });

  // The default waitForWarmOnInit() returns true, so any warming cluster blocks CDS.
  const std::string cluster_yaml = R"EOF(
    name: default_wait_cluster
    connect_timeout: 0.250s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      cluster_name: default_wait_cluster
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11001
  )EOF";
  auto cluster_config = parseClusterFromV3Yaml(cluster_yaml);

  std::shared_ptr<MockClusterMockPrioritySet> mock_cluster =
      std::make_shared<NiceMock<MockClusterMockPrioritySet>>();
  mock_cluster->info_->name_ = "default_wait_cluster";
  EXPECT_CALL(*mock_cluster, initialize(_));
  EXPECT_CALL(factory_, clusterFromProto_(ProtoEq(cluster_config), _, true))
      .WillOnce(Return(std::make_pair(mock_cluster, nullptr)));

  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(cluster_config, "v1"));
  EXPECT_TRUE(cds_paused);
}

// Removing a warming cluster that was holding a CDS pause handle should release the pause.
TEST_F(ClusterManagerImplTest, RemovingWarmingClusterReleasesCdsPause) {
  std::shared_ptr<NiceMock<Config::MockGrpcMux>> ads_mux =
      std::make_shared<NiceMock<Config::MockGrpcMux>>();
  ON_CALL(factory_.server_context_.xds_manager_, adsMux()).WillByDefault(Return(ads_mux));
  create(defaultConfig());

  bool cds_paused = false;
  bool cds_resumed = false;
  ON_CALL(factory_.server_context_.xds_manager_,
          pause(Config::getTypeUrl<envoy::config::cluster::v3::Cluster>()))
      .WillByDefault([&](const std::string&) -> Config::ScopedResume {
        cds_paused = true;
        return makePauseHandle(cds_resumed);
      });

  const std::string cluster_yaml = R"EOF(
    name: warming_cluster
    connect_timeout: 0.250s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      cluster_name: warming_cluster
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11001
  )EOF";
  auto cluster_config = parseClusterFromV3Yaml(cluster_yaml);

  std::shared_ptr<MockClusterMockPrioritySet> mock_cluster =
      std::make_shared<NiceMock<MockClusterMockPrioritySet>>();
  mock_cluster->info_->name_ = "warming_cluster";
  EXPECT_CALL(*mock_cluster, initialize(_)); // never resolves
  EXPECT_CALL(factory_, clusterFromProto_(ProtoEq(cluster_config), _, true))
      .WillOnce(Return(std::make_pair(mock_cluster, nullptr)));

  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(cluster_config, "v1"));
  EXPECT_TRUE(cds_paused);
  EXPECT_FALSE(cds_resumed);

  // Remove the warming cluster — its CDS pause handle should be released.
  EXPECT_TRUE(cluster_manager_->removeCluster("warming_cluster"));
  EXPECT_TRUE(cds_resumed);
}

// When a warming cluster is updated in-place from wait_for_warm_on_init: true to false,
// the existing CDS pause handle must be released immediately.
TEST_F(ClusterManagerImplTest, UpdatingWarmingClusterToSkipCdsPauseReleasesHandle) {
  std::shared_ptr<NiceMock<Config::MockGrpcMux>> ads_mux =
      std::make_shared<NiceMock<Config::MockGrpcMux>>();
  ON_CALL(factory_.server_context_.xds_manager_, adsMux()).WillByDefault(Return(ads_mux));
  create(defaultConfig());

  bool cds_paused = false;
  bool cds_resumed = false;
  ON_CALL(factory_.server_context_.xds_manager_,
          pause(Config::getTypeUrl<envoy::config::cluster::v3::Cluster>()))
      .WillByDefault([&](const std::string&) -> Config::ScopedResume {
        cds_paused = true;
        return makePauseHandle(cds_resumed);
      });

  // add cluster with wait_for_warm_on_init: true (default), CDS should be paused.
  const std::string cluster_yaml_v1 = R"EOF(
    name: cluster_a
    connect_timeout: 0.250s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      cluster_name: cluster_a
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11001
  )EOF";
  auto cluster_config_v1 = parseClusterFromV3Yaml(cluster_yaml_v1);

  std::shared_ptr<MockClusterMockPrioritySet> cluster_v1 =
      std::make_shared<NiceMock<MockClusterMockPrioritySet>>();
  cluster_v1->info_->name_ = "cluster_a";
  // wait_for_warm_on_init defaults to true on the mock — cluster blocks CDS.
  EXPECT_CALL(*cluster_v1, initialize(_));
  EXPECT_CALL(factory_, clusterFromProto_(ProtoEq(cluster_config_v1), _, true))
      .WillOnce(Return(std::make_pair(cluster_v1, nullptr)));

  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(cluster_config_v1, "v1"));
  EXPECT_TRUE(cds_paused);
  EXPECT_FALSE(cds_resumed);

  // update the same cluster with wait_for_warm_on_init: false.
  auto cluster_config_v2 = parseClusterFromV3Yaml(cluster_yaml_v1);
  cluster_config_v2.mutable_per_connection_buffer_limit_bytes()->set_value(12345);

  std::shared_ptr<MockClusterMockPrioritySet> cluster_v2 =
      std::make_shared<NiceMock<MockClusterMockPrioritySet>>();
  cluster_v2->info_->name_ = "cluster_a";
  ON_CALL(*cluster_v2->info_, waitForWarmOnInit()).WillByDefault(Return(false));
  EXPECT_CALL(*cluster_v2, initialize(_));
  EXPECT_CALL(factory_, clusterFromProto_(ProtoEq(cluster_config_v2), _, true))
      .WillOnce(Return(std::make_pair(cluster_v2, nullptr)));

  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(cluster_config_v2, "v2"));
  // CDS pause handle must have been released even though the cluster is still warming.
  EXPECT_TRUE(cds_resumed);
}

// shutdown() must cancel the CDS pause handle before cds_pauses_.clear() fires the
// destructor.
TEST_F(ClusterManagerImplTest, ShutdownCancelsCdsPauseBeforeMuxTeardown) {
  std::shared_ptr<NiceMock<Config::MockGrpcMux>> ads_mux =
      std::make_shared<NiceMock<Config::MockGrpcMux>>();
  ON_CALL(factory_.server_context_.xds_manager_, adsMux()).WillByDefault(Return(ads_mux));
  create(defaultConfig());

  bool cds_paused = false;
  bool cds_resumed = false;
  ON_CALL(factory_.server_context_.xds_manager_,
          pause(Config::getTypeUrl<envoy::config::cluster::v3::Cluster>()))
      .WillByDefault([&](const std::string&) -> Config::ScopedResume {
        cds_paused = true;
        return makePauseHandle(cds_resumed);
      });

  // Add a warming cluster so a live CDS pause handle is acquired.
  const std::string cluster_yaml = R"EOF(
    name: warming_cluster
    connect_timeout: 0.250s
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      cluster_name: warming_cluster
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: 11001
  )EOF";
  auto cluster_config = parseClusterFromV3Yaml(cluster_yaml);
  std::shared_ptr<MockClusterMockPrioritySet> mock_cluster =
      std::make_shared<NiceMock<MockClusterMockPrioritySet>>();
  mock_cluster->info_->name_ = "warming_cluster";
  std::function<void()> init_cb;
  EXPECT_CALL(*mock_cluster, initialize(_)).WillOnce(SaveArg<0>(&init_cb));
  EXPECT_CALL(factory_, clusterFromProto_(ProtoEq(cluster_config), _, true))
      .WillOnce(Return(std::make_pair(mock_cluster, nullptr)));
  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(cluster_config, "v1"));
  // Confirm a handle was actually acquired, without this the shutdown assertion is vacuous.
  EXPECT_TRUE(cds_paused);

  // shutdown() calls cancel() on each handle before cds_pauses_.clear(). cancel() replaces
  // the resume lambda with a no-op, so when clear() fires the Cleanup destructor the
  // original resume callback is never invoked.
  cluster_manager_->shutdown();
  EXPECT_FALSE(cds_resumed);
}

TEST_F(ClusterManagerImplTest, StaticClusterWireFormatAny) {
  time_system_.setSystemTime(std::chrono::milliseconds(1234567891234));
  const std::string yaml = R"EOF(
  static_resources:
    clusters:
    - name: static_cluster
      connect_timeout: 0.250s
      type: STATIC
      lb_policy: ROUND_ROBIN
      load_assignment:
        cluster_name: static_cluster
        endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11001
  )EOF";
  const auto bootstrap = parseBootstrapFromV3Yaml(yaml);
  const auto& expected_cluster = bootstrap.static_resources().clusters(0);
  create(bootstrap);

  const auto& active_clusters = cluster_manager_->activeClusterData();
  auto it = active_clusters.find("static_cluster");
  ASSERT_NE(it, active_clusters.end());

  const Protobuf::Any& cluster_any = it->second->clusterConfigAny();
#if defined(ENVOY_ENABLE_FULL_PROTOS)
  EXPECT_EQ("type.googleapis.com/envoy.config.cluster.v3.Cluster", cluster_any.type_url());
#else
  EXPECT_EQ("envoy.config.cluster.v3.Cluster", cluster_any.type_url());
#endif

  Protobuf::Any expected_any;
  MessageUtil::packFrom(expected_any, expected_cluster);
  EXPECT_EQ(expected_any.type_url(), cluster_any.type_url());
  EXPECT_EQ(expected_any.value(), cluster_any.value());

  checkConfigDump(R"EOF(
static_clusters:
  - cluster:
      "@type": type.googleapis.com/envoy.config.cluster.v3.Cluster
      name: static_cluster
      connect_timeout: 0.250s
      type: STATIC
      lb_policy: ROUND_ROBIN
      load_assignment:
        cluster_name: static_cluster
        endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11001
    last_updated:
      seconds: 1234567891
      nanos: 234000000
dynamic_active_clusters:
dynamic_warming_clusters:
)EOF");

  Matchers::MockStringMatcher mock_matcher;
  EXPECT_CALL(mock_matcher, match("static_cluster")).WillOnce(Return(false));
  checkConfigDump(R"EOF(
static_clusters:
dynamic_active_clusters:
dynamic_warming_clusters:
)EOF",
                  mock_matcher);
}

TEST_F(ClusterManagerImplTest, DynamicWarmingClusterWireFormatAny) {
  time_system_.setSystemTime(std::chrono::milliseconds(1234567891234));
  createWithBasicStaticCluster();

  const std::string warming_cluster_yaml_v1 = R"EOF(
    name: warming_cluster
    connect_timeout: 0.25s
    type: EDS
    eds_cluster_config:
      eds_config:
        path_config_source:
          path: /dev/null
  )EOF";
  auto warming_cluster_config_v1 = parseClusterFromV3Yaml(warming_cluster_yaml_v1);

  // Mock the cluster creation for the initial warming cluster.
  std::shared_ptr<MockClusterMockPrioritySet> warming_cluster_v1 =
      std::make_shared<NiceMock<MockClusterMockPrioritySet>>();
  warming_cluster_v1->info_->name_ = "warming_cluster";
  std::function<void()> cluster_init_callback_v1;
  EXPECT_CALL(*warming_cluster_v1, initialize(_)).WillOnce(SaveArg<0>(&cluster_init_callback_v1));
  EXPECT_CALL(factory_, clusterFromProto_(ProtoEq(warming_cluster_config_v1), _, true))
      .WillOnce(Return(std::make_pair(warming_cluster_v1, nullptr)));

  // Add the cluster.
  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(warming_cluster_config_v1, "version1"));

  // Verify it is in warmingClusterData().
  EXPECT_EQ(1, cluster_manager_->warmingClusterData().size());
  auto it_v1 = cluster_manager_->warmingClusterData().find("warming_cluster");
  ASSERT_NE(it_v1, cluster_manager_->warmingClusterData().end());
#if defined(ENVOY_ENABLE_FULL_PROTOS)
  EXPECT_EQ("type.googleapis.com/envoy.config.cluster.v3.Cluster",
            it_v1->second->clusterConfigAny().type_url());
#else
  EXPECT_EQ("envoy.config.cluster.v3.Cluster", it_v1->second->clusterConfigAny().type_url());
#endif

  // Replace the already-warming cluster to exercise the cluster_entry_it != cluster_map.end()
  // branch of loadCluster.
  const std::string warming_cluster_yaml_v2 = R"EOF(
    name: warming_cluster
    connect_timeout: 1s
    type: EDS
    eds_cluster_config:
      eds_config:
        path_config_source:
          path: /dev/null
  )EOF";
  auto warming_cluster_config_v2 = parseClusterFromV3Yaml(warming_cluster_yaml_v2);
  std::shared_ptr<MockClusterMockPrioritySet> warming_cluster_v2 =
      std::make_shared<NiceMock<MockClusterMockPrioritySet>>();
  warming_cluster_v2->info_->name_ = "warming_cluster";
  std::function<void()> cluster_init_callback_v2;
  EXPECT_CALL(*warming_cluster_v2, initialize(_)).WillOnce(SaveArg<0>(&cluster_init_callback_v2));
  EXPECT_CALL(factory_, clusterFromProto_(ProtoEq(warming_cluster_config_v2), _, true))
      .WillOnce(Return(std::make_pair(warming_cluster_v2, nullptr)));

  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(warming_cluster_config_v2, "version2"));

  // Verify warmingClusterData() holds updated clusterConfigAny().
  EXPECT_EQ(1, cluster_manager_->warmingClusterData().size());
  auto it_v2 = cluster_manager_->warmingClusterData().find("warming_cluster");
  ASSERT_NE(it_v2, cluster_manager_->warmingClusterData().end());
#if defined(ENVOY_ENABLE_FULL_PROTOS)
  EXPECT_EQ("type.googleapis.com/envoy.config.cluster.v3.Cluster",
            it_v2->second->clusterConfigAny().type_url());
#else
  EXPECT_EQ("envoy.config.cluster.v3.Cluster", it_v2->second->clusterConfigAny().type_url());
#endif
  Protobuf::Any expected_v2_any;
  MessageUtil::packFrom(expected_v2_any, warming_cluster_config_v2);
  EXPECT_EQ(expected_v2_any.value(), it_v2->second->clusterConfigAny().value());

  // Verify checkConfigDump outputs dynamic_warming_clusters.
  checkConfigDump(R"EOF(
static_clusters:
  - cluster:
      "@type": type.googleapis.com/envoy.config.cluster.v3.Cluster
      name: cluster_1
      connect_timeout: 0.250s
      type: STATIC
      lb_policy: ROUND_ROBIN
      load_assignment:
        cluster_name: cluster_1
        endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11001
    last_updated:
      seconds: 1234567891
      nanos: 234000000
dynamic_active_clusters:
dynamic_warming_clusters:
  - version_info: version2
    cluster:
      "@type": type.googleapis.com/envoy.config.cluster.v3.Cluster
      name: warming_cluster
      connect_timeout: 1s
      type: EDS
      eds_cluster_config:
        eds_config:
          path_config_source:
            path: /dev/null
    last_updated:
      seconds: 1234567891
      nanos: 234000000
)EOF");

  // Verify name_matcher filtering on warming clusters.
  {
    Matchers::MockStringMatcher mock_matcher;
    EXPECT_CALL(mock_matcher, match("cluster_1")).WillOnce(Return(true));
    EXPECT_CALL(mock_matcher, match("warming_cluster")).WillOnce(Return(false));
    checkConfigDump(R"EOF(
static_clusters:
  - cluster:
      "@type": type.googleapis.com/envoy.config.cluster.v3.Cluster
      name: cluster_1
      connect_timeout: 0.250s
      type: STATIC
      lb_policy: ROUND_ROBIN
      load_assignment:
        cluster_name: cluster_1
        endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11001
    last_updated:
      seconds: 1234567891
      nanos: 234000000
dynamic_active_clusters:
dynamic_warming_clusters:
)EOF",
                    mock_matcher);
  }

  // Finish initialization. This moves the cluster from warming to active.
  cluster_init_callback_v2();

  // Verify warmingClusterData() is now empty and activeClusterData() has warming_cluster.
  EXPECT_TRUE(cluster_manager_->warmingClusterData().empty());
  auto active_it = cluster_manager_->activeClusterData().find("warming_cluster");
  ASSERT_NE(active_it, cluster_manager_->activeClusterData().end());
#if defined(ENVOY_ENABLE_FULL_PROTOS)
  EXPECT_EQ("type.googleapis.com/envoy.config.cluster.v3.Cluster",
            active_it->second->clusterConfigAny().type_url());
#else
  EXPECT_EQ("envoy.config.cluster.v3.Cluster", active_it->second->clusterConfigAny().type_url());
#endif
  EXPECT_EQ(expected_v2_any.value(), active_it->second->clusterConfigAny().value());

  // Verify checkConfigDump populates dynamic_active_clusters.
  checkConfigDump(R"EOF(
static_clusters:
  - cluster:
      "@type": type.googleapis.com/envoy.config.cluster.v3.Cluster
      name: cluster_1
      connect_timeout: 0.250s
      type: STATIC
      lb_policy: ROUND_ROBIN
      load_assignment:
        cluster_name: cluster_1
        endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11001
    last_updated:
      seconds: 1234567891
      nanos: 234000000
dynamic_active_clusters:
  - version_info: version2
    cluster:
      "@type": type.googleapis.com/envoy.config.cluster.v3.Cluster
      name: warming_cluster
      connect_timeout: 1s
      type: EDS
      eds_cluster_config:
        eds_config:
          path_config_source:
            path: /dev/null
    last_updated:
      seconds: 1234567891
      nanos: 234000000
dynamic_warming_clusters:
)EOF");
}

TEST_F(ClusterManagerImplTest, WireFormatAnyWithNestedAnyAndMaps) {
  time_system_.setSystemTime(std::chrono::milliseconds(1234567891234));
  const std::string static_yaml = R"EOF(
  static_resources:
    clusters:
    - name: static_cluster
      connect_timeout: 0.250s
      type: STATIC
      lb_policy: ROUND_ROBIN
      typed_extension_protocol_options:
        envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
          "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
          explicit_http_config:
            http2_protocol_options: {}
      metadata:
        typed_filter_metadata:
          b_filter:
            "@type": type.googleapis.com/google.protobuf.StringValue
            value: second
          a_filter:
            "@type": type.googleapis.com/google.protobuf.StringValue
            value: first
      load_assignment:
        cluster_name: static_cluster
        endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11001
  )EOF";
  const auto bootstrap = parseBootstrapFromV3Yaml(static_yaml);
  const auto& static_cluster = bootstrap.static_resources().clusters(0);
  create(bootstrap);

  const std::string dynamic_yaml = R"EOF(
    name: dynamic_cluster
    connect_timeout: 0.500s
    type: EDS
    eds_cluster_config:
      eds_config:
        path_config_source:
          path: /dev/null
    typed_extension_protocol_options:
      envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
        "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
        explicit_http_config:
          http_protocol_options: {}
    metadata:
      typed_filter_metadata:
        z_key:
          "@type": type.googleapis.com/google.protobuf.StringValue
          value: z_val
        a_key:
          "@type": type.googleapis.com/google.protobuf.StringValue
          value: a_val
  )EOF";
  const auto dynamic_cluster = parseClusterFromV3Yaml(dynamic_yaml);

  std::shared_ptr<MockClusterMockPrioritySet> mock_dynamic_cluster =
      std::make_shared<NiceMock<MockClusterMockPrioritySet>>();
  mock_dynamic_cluster->info_->name_ = "dynamic_cluster";
  std::function<void()> cluster_init_callback;
  EXPECT_CALL(*mock_dynamic_cluster, initialize(_)).WillOnce(SaveArg<0>(&cluster_init_callback));
  EXPECT_CALL(factory_, clusterFromProto_(ProtoEq(dynamic_cluster), _, true))
      .WillOnce(Return(std::make_pair(mock_dynamic_cluster, nullptr)));

  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(dynamic_cluster, "version1"));

  auto verify_dumped_cluster = [](const Protobuf::Any& dumped_any,
                                  const envoy::config::cluster::v3::Cluster& expected_cluster) {
    Protobuf::Any expected_any;
    MessageUtil::packFrom(expected_any, expected_cluster);
    EXPECT_EQ(expected_any.type_url(), dumped_any.type_url());
    EXPECT_EQ(MessageUtil::serializeDeterministically(expected_cluster), dumped_any.value());

    envoy::config::cluster::v3::Cluster unpacked_cluster;
    EXPECT_OK(MessageUtil::unpackTo(dumped_any, unpacked_cluster));
    EXPECT_TRUE(TestUtility::protoEqual(expected_cluster, unpacked_cluster));
  };

  auto dump_clusters = [&]() {
    auto message_ptr =
        factory_.server_context_.admin_.config_tracker_.config_tracker_callbacks_["clusters"](
            Matchers::UniversalStringMatcher());
    return Envoy::Protobuf::DynamicCastMessage<envoy::admin::v3::ClustersConfigDump>(*message_ptr);
  };

  {
    const auto dump = dump_clusters();
    ASSERT_EQ(1, dump.static_clusters_size());
    verify_dumped_cluster(dump.static_clusters(0).cluster(), static_cluster);
    ASSERT_EQ(1, dump.dynamic_warming_clusters_size());
    verify_dumped_cluster(dump.dynamic_warming_clusters(0).cluster(), dynamic_cluster);
    EXPECT_EQ(0, dump.dynamic_active_clusters_size());
  }

  // Promote the dynamic cluster from warming to active and verify /config_dump again.
  cluster_init_callback();

  {
    const auto dump = dump_clusters();
    ASSERT_EQ(1, dump.static_clusters_size());
    verify_dumped_cluster(dump.static_clusters(0).cluster(), static_cluster);
    EXPECT_EQ(0, dump.dynamic_warming_clusters_size());
    ASSERT_EQ(1, dump.dynamic_active_clusters_size());
    verify_dumped_cluster(dump.dynamic_active_clusters(0).cluster(), dynamic_cluster);
  }
}

namespace {

envoy::config::cluster::v3::Cluster
makeStaticCluster(absl::string_view name, uint32_t port = 11001,
                  absl::string_view connect_timeout = "0.250s") {
  return parseClusterFromV3Yaml(fmt::format(R"EOF(
    name: {}
    connect_timeout: {}
    type: STATIC
    lb_policy: ROUND_ROBIN
    load_assignment:
      cluster_name: {}
      endpoints:
      - lb_endpoints:
        - endpoint:
            address:
              socket_address:
                address: 127.0.0.1
                port_value: {}
  )EOF",
                                            name, connect_timeout, name, port));
}

} // namespace

// Verifies that dynamic cluster additions within an RAII batch successfully defer
// and apply thread-local cluster creation upon batch destruction.
TEST_F(ClusterManagerImplTest, BatchClusterUpdatesBasic) {
  createWithBasicStaticCluster();
  EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster("cluster_1"));

  {
    auto batch = cluster_manager_->createSourceBatch();
    EXPECT_NE(nullptr, batch);
    EXPECT_TRUE(
        *cluster_manager_->addOrUpdateCluster(makeStaticCluster("added_via_api"), "v1", true));
    EXPECT_TRUE(cluster_manager_->hasCluster("added_via_api"));
  }

  EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster("added_via_api"));
}

// Verifies that nested RAII batches properly increment and decrement the active batch
// counter, ensuring that pending thread-local callbacks are only flushed in a single broadcast
// when the outermost batch exits its scope.
TEST_F(ClusterManagerImplTest, BatchClusterUpdatesNested) {
  createWithBasicStaticCluster();

  {
    EXPECT_CALL(factory_.tls_, runOnAllThreads(_)).Times(0);

    auto outer_batch = cluster_manager_->createSourceBatch();
    EXPECT_NE(nullptr, outer_batch);
    EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(
        makeStaticCluster("nested_outer_cluster", 11015), "v1", true));

    {
      auto inner_batch = cluster_manager_->createSourceBatch();
      EXPECT_NE(nullptr, inner_batch);
      EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(
          makeStaticCluster("nested_inner_cluster", 11016), "v1", true));
    }
    // Inner batch ended without broadcasting.
    EXPECT_TRUE(cluster_manager_->hasCluster("nested_outer_cluster"));
    EXPECT_TRUE(cluster_manager_->hasCluster("nested_inner_cluster"));
    EXPECT_EQ(nullptr, cluster_manager_->getThreadLocalCluster("nested_outer_cluster"));
    EXPECT_EQ(nullptr, cluster_manager_->getThreadLocalCluster("nested_inner_cluster"));

    Mock::VerifyAndClearExpectations(&factory_.tls_);
    // Closing the outermost batch dispatches a single broadcast for both updates.
    EXPECT_CALL(factory_.tls_, runOnAllThreads(_)).Times(1);
  }

  EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster("nested_outer_cluster"));
  EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster("nested_inner_cluster"));
}

// Verifies that when the batching runtime feature flag is disabled, createSourceBatch()
// returns nullptr and cluster additions/removals fall back to immediate unbatched thread-local
// dispatch.
TEST_F(ClusterManagerImplTest, BatchClusterUpdatesDisabledByRuntime) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.batch_cluster_updates", "false"}});

  createWithBasicStaticCluster();
  EXPECT_EQ(nullptr, cluster_manager_->createSourceBatch());

  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(makeStaticCluster("immediate_cluster", 11002),
                                                    "v1", true));
  EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster("immediate_cluster"));

  EXPECT_TRUE(cluster_manager_->removeCluster("immediate_cluster", true));
  EXPECT_EQ(nullptr, cluster_manager_->getThreadLocalCluster("immediate_cluster"));
}

// Verifies that creating and destroying an RAII batch without any cluster modifications
// is a safe no-op and does not disrupt existing thread-local clusters.
TEST_F(ClusterManagerImplTest, BatchClusterUpdatesEmptyBatch) {
  createWithBasicStaticCluster();

  {
    auto batch = cluster_manager_->createSourceBatch();
    EXPECT_NE(nullptr, batch);
  }

  EXPECT_TRUE(cluster_manager_->hasCluster("cluster_1"));
  EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster("cluster_1"));
}

// Verifies that cluster removals performed within an active RAII batch defer thread-local
// cluster destruction and update callback notifications until batch destruction.
TEST_F(ClusterManagerImplTest, BatchClusterUpdatesRemoval) {
  createWithBasicStaticCluster();
  EXPECT_TRUE(
      *cluster_manager_->addOrUpdateCluster(makeStaticCluster("added_via_api"), "v1", true));
  EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster("added_via_api"));

  {
    auto batch = cluster_manager_->createSourceBatch();
    EXPECT_NE(nullptr, batch);
    EXPECT_TRUE(cluster_manager_->removeCluster("added_via_api", true));
    EXPECT_FALSE(cluster_manager_->hasCluster("added_via_api"));
  }

  EXPECT_EQ(nullptr, cluster_manager_->getThreadLocalCluster("added_via_api"));
}

// Verifies that adding and removing the same cluster within a single batch correctly
// processes both actions in order without stale worker thread state.
TEST_F(ClusterManagerImplTest, BatchClusterUpdatesInterleavedAddAndRemoveSameCluster) {
  createWithBasicStaticCluster();

  {
    auto batch = cluster_manager_->createSourceBatch();
    EXPECT_NE(nullptr, batch);

    EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(makeStaticCluster("ephemeral_cluster", 11003),
                                                      "v1", true));
    EXPECT_TRUE(cluster_manager_->hasCluster("ephemeral_cluster"));

    EXPECT_TRUE(cluster_manager_->removeCluster("ephemeral_cluster", true));
    EXPECT_FALSE(cluster_manager_->hasCluster("ephemeral_cluster"));
  }

  EXPECT_EQ(nullptr, cluster_manager_->getThreadLocalCluster("ephemeral_cluster"));
}

// Verifies that removing and subsequently re-adding a cluster in the same batch
// leaves the cluster active and healthy on thread-local instances.
TEST_F(ClusterManagerImplTest, BatchClusterUpdatesRemoveAndReAddSameCluster) {
  createWithBasicStaticCluster();

  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(
      makeStaticCluster("readd_cluster", 11000, "0.250s"), "v1", true));
  EXPECT_TRUE(cluster_manager_->hasCluster("readd_cluster"));
  EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster("readd_cluster"));

  {
    auto batch = cluster_manager_->createSourceBatch();
    EXPECT_NE(nullptr, batch);

    EXPECT_TRUE(cluster_manager_->removeCluster("readd_cluster", true));
    EXPECT_FALSE(cluster_manager_->hasCluster("readd_cluster"));

    EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(
        makeStaticCluster("readd_cluster", 11004, "0.500s"), "v2", true));
    EXPECT_TRUE(cluster_manager_->hasCluster("readd_cluster"));
  }

  EXPECT_TRUE(cluster_manager_->hasCluster("readd_cluster"));
  EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster("readd_cluster"));
}

// Verifies that multiple sequential RAII batch update scopes execute correctly on the same
// cluster manager instance and that pending actions are cleared after each batch flush.
TEST_F(ClusterManagerImplTest, BatchClusterUpdatesSequentialBatches) {
  createWithBasicStaticCluster();

  // First batch adds seq_cluster_1
  {
    auto b1 = cluster_manager_->createSourceBatch();
    EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(makeStaticCluster("seq_cluster_1", 11013),
                                                      "v1", true));
  }
  EXPECT_TRUE(cluster_manager_->hasCluster("seq_cluster_1"));
  EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster("seq_cluster_1"));

  // Second batch adds seq_cluster_2 and removes seq_cluster_1
  {
    auto b2 = cluster_manager_->createSourceBatch();
    EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(makeStaticCluster("seq_cluster_2", 11014),
                                                      "v1", true));
    EXPECT_TRUE(cluster_manager_->removeCluster("seq_cluster_1", true));
  }
  EXPECT_FALSE(cluster_manager_->hasCluster("seq_cluster_1"));
  EXPECT_EQ(nullptr, cluster_manager_->getThreadLocalCluster("seq_cluster_1"));
  EXPECT_TRUE(cluster_manager_->hasCluster("seq_cluster_2"));
  EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster("seq_cluster_2"));
}

// Verifies that accumulating clusters in a batch triggers an intermediate flush when reaching
// DefaultMaxClusterUpdateBatchSize (32), making the first 32 clusters visible in thread-local
// storage before the batch scope even exits.
TEST_F(ClusterManagerImplTest, BatchClusterUpdatesDefaultCapacityFlush) {
  createWithBasicStaticCluster();

  {
    auto batch = cluster_manager_->createSourceBatch();
    EXPECT_NE(nullptr, batch);

    // Queue 31 clusters; since batch size is 32, no intermediate flush has happened yet.
    for (int i = 0; i < 31; ++i) {
      EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(
          makeStaticCluster(fmt::format("cap_cluster_{}", i), 11100 + i), "v1", true));
    }
    // Verify none of the 31 clusters have been dispatched to TLS yet.
    for (int i = 0; i < 31; ++i) {
      EXPECT_EQ(nullptr, cluster_manager_->getThreadLocalCluster(fmt::format("cap_cluster_{}", i)));
    }

    // Adding the 32nd cluster hits DefaultMaxClusterUpdateBatchSize (32) and triggers an
    // intermediate flush.
    EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(makeStaticCluster("cap_cluster_31", 11131),
                                                      "v1", true));

    // All 32 clusters should now be available in TLS while the batch scope is still active.
    for (int i = 0; i < 32; ++i) {
      EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster(fmt::format("cap_cluster_{}", i)));
    }

    // Adding a 33rd cluster queues into the next batch window and is not immediately visible.
    EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(makeStaticCluster("cap_cluster_32", 11132),
                                                      "v1", true));
    EXPECT_EQ(nullptr, cluster_manager_->getThreadLocalCluster("cap_cluster_32"));
  }

  // Once the batch scope exits, the remaining queued cluster (cluster 32) is flushed.
  EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster("cap_cluster_32"));
}

// Verifies that disabling the batch cluster updates runtime feature flag mid-batch maintains
// consistent state: queued batch actions flush cleanly upon batch destruction, and subsequent
// operations fallback to unbatched execution.
TEST_F(ClusterManagerImplTest, BatchClusterUpdatesMidBatchRuntimeDisable) {
  TestScopedRuntime scoped_runtime;
  createWithBasicStaticCluster();

  {
    auto batch = cluster_manager_->createSourceBatch();
    EXPECT_NE(nullptr, batch);

    EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(makeStaticCluster("mid_batch_c1", 11030),
                                                      "v1", true));

    // Disable the runtime flag mid-batch while batch is still active.
    scoped_runtime.mergeValues({{"envoy.reloadable_features.batch_cluster_updates", "false"}});

    EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(makeStaticCluster("mid_batch_c2", 11031),
                                                      "v1", true));
    // Since batch is active, actions were queued and are not yet in TLS.
    EXPECT_EQ(nullptr, cluster_manager_->getThreadLocalCluster("mid_batch_c1"));
    EXPECT_EQ(nullptr, cluster_manager_->getThreadLocalCluster("mid_batch_c2"));
  }

  // Batch destruction flushed all pending actions regardless of mid-batch runtime flag flip.
  EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster("mid_batch_c1"));
  EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster("mid_batch_c2"));

  // New batch creation now returns nullptr due to runtime flag being disabled.
  EXPECT_EQ(nullptr, cluster_manager_->createSourceBatch());

  // Subsequent updates are applied immediately unbatched.
  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(
      makeStaticCluster("immediate_after_disable", 11032), "v1", true));
  EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster("immediate_after_disable"));
}
// Verifies that ADS mux startup is deferred when creating a batch prior to initialize(), and
// starts upon outermost batch destruction.
TEST_F(ClusterManagerImplTest, BatchClusterUpdatesDeferredAdsMuxStartupInActiveBatch) {
  std::shared_ptr<NiceMock<Config::MockGrpcMux>> ads_mux =
      std::make_shared<NiceMock<Config::MockGrpcMux>>();
  ON_CALL(factory_.server_context_.xds_manager_, adsMux()).WillByDefault(Return(ads_mux));

  const std::string yaml = R"EOF(
  dynamic_resources:
    ads_config:
      api_type: GRPC
      transport_api_version: V3
      grpc_services:
      - envoy_grpc:
          cluster_name: ads_cluster
  static_resources:
    clusters:
    - name: cluster_0
      connect_timeout: 0.250s
      type: STATIC
      lb_policy: ROUND_ROBIN
      load_assignment:
        cluster_name: cluster_0
        endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11000
    - name: ads_cluster
      connect_timeout: 0.250s
      type: STATIC
      lb_policy: ROUND_ROBIN
      load_assignment:
        cluster_name: ads_cluster
        endpoints:
        - lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: 127.0.0.1
                  port_value: 11001
  )EOF";

  const auto bootstrap = parseBootstrapFromV3Yaml(yaml);
  cluster_manager_ = TestClusterManagerImpl::createTestClusterManager(bootstrap, factory_,
                                                                      factory_.server_context_);
  ON_CALL(factory_.server_context_, clusterManager()).WillByDefault(ReturnRef(*cluster_manager_));

  EXPECT_CALL(*ads_mux, start()).Times(0);

  {
    auto batch = cluster_manager_->createSourceBatch();
    EXPECT_NE(nullptr, batch);
    THROW_IF_NOT_OK(cluster_manager_->initialize(bootstrap));
    cluster_manager_->setPrimaryClustersInitializedCb([this, &bootstrap]() {
      THROW_IF_NOT_OK(cluster_manager_->initializeSecondaryClusters(bootstrap));
    });

    Mock::VerifyAndClearExpectations(ads_mux.get());
    EXPECT_CALL(*ads_mux, start());
  }

  EXPECT_TRUE(cluster_manager_->hasCluster("cluster_0"));
  EXPECT_TRUE(cluster_manager_->hasCluster("ads_cluster"));
  EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster("cluster_0"));
  EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster("ads_cluster"));
}

// Verifies that removed-host drains go through the batch queue so workers apply the membership
// update (dropping the removed host) before draining its connection pools, in a single broadcast.
TEST_F(ClusterManagerImplTest, BatchClusterUpdatesRemoveHostsQueuedInOrder) {
  create(defaultConfig());

  const auto dynamic_cluster = parseClusterFromV3Yaml(R"EOF(
    name: dynamic_eds_cluster
    connect_timeout: 0.250s
    type: EDS
    eds_cluster_config:
      eds_config:
        path_config_source:
          path: /dev/null
  )EOF");

  auto mock_cluster = std::make_shared<NiceMock<MockClusterMockPrioritySet>>();
  mock_cluster->info_->name_ = "dynamic_eds_cluster";
  HostSharedPtr host1 = makeTestHost(mock_cluster->info_, "tcp://127.0.0.1:80");
  mock_cluster->priority_set_.getMockHostSet(0)->hosts_ = {host1};
  mock_cluster->priority_set_.getMockHostSet(0)->healthy_hosts_ = {host1};

  std::function<void()> cluster_init_callback;
  EXPECT_CALL(*mock_cluster, initialize(_)).WillOnce(SaveArg<0>(&cluster_init_callback));
  EXPECT_CALL(factory_, clusterFromProto_(ProtoEq(dynamic_cluster), _, true))
      .WillOnce(Return(std::make_pair(mock_cluster, nullptr)));

  EXPECT_TRUE(*cluster_manager_->addOrUpdateCluster(dynamic_cluster, "v1"));
  cluster_init_callback();

  ThreadLocalCluster* tls_cluster = cluster_manager_->getThreadLocalCluster("dynamic_eds_cluster");
  ASSERT_NE(nullptr, tls_cluster);

  // Attach a mock HTTP connection pool for host1 so removeHosts() triggers drainConnections().
  auto* pool = new NiceMock<Http::ConnectionPool::MockInstance>();
  EXPECT_CALL(factory_, allocateConnPool_(_, _, _, _, _, _, _)).WillOnce(Return(pool));
  auto pool_data =
      tls_cluster->httpConnPool(host1, ResourcePriority::Default, Http::Protocol::Http11, nullptr);
  ASSERT_TRUE(pool_data.has_value());

  std::vector<std::string> events;
  auto member_cb_handle = tls_cluster->prioritySet().addMemberUpdateCb(
      [&events, host1](const HostVector&, const HostVector& hosts_removed) {
        if (!hosts_removed.empty() && hosts_removed[0] == host1) {
          events.push_back("membership_updated");
        }
      });
  EXPECT_CALL(*pool, drainConnections(ConnectionPool::DrainBehavior::DrainAndDelete))
      .WillOnce([&events](ConnectionPool::DrainBehavior) { events.push_back("pool_drained"); });

  {
    EXPECT_CALL(factory_.tls_, runOnAllThreads(_)).Times(0);
    auto batch = cluster_manager_->createSourceBatch();
    ASSERT_NE(nullptr, batch);

    mock_cluster->priority_set_.getMockHostSet(0)->hosts_.clear();
    mock_cluster->priority_set_.getMockHostSet(0)->healthy_hosts_.clear();
    mock_cluster->priority_set_.runUpdateCallbacks(0, {}, {host1});

    EXPECT_TRUE(events.empty());
    Mock::VerifyAndClearExpectations(&factory_.tls_);
    EXPECT_CALL(factory_.tls_, runOnAllThreads(_)).Times(1);
  }

  EXPECT_EQ(events, (std::vector<std::string>{"membership_updated", "pool_drained"}));
}

// Verifies that direct thread-local posts on the cluster manager slot (such as drainConnections)
// flush any queued batch callbacks first so they never overtake queued cluster additions/updates.
TEST_F(ClusterManagerImplTest, BatchClusterUpdatesDirectPostFlushesQueueFirst) {
  createWithBasicStaticCluster();

  {
    EXPECT_CALL(factory_.tls_, runOnAllThreads(_)).Times(0);
    auto batch = cluster_manager_->createSourceBatch();
    ASSERT_NE(nullptr, batch);

    EXPECT_TRUE(
        *cluster_manager_->addOrUpdateCluster(makeStaticCluster("batched_cluster", 11099), "v1"));
    EXPECT_EQ(nullptr, cluster_manager_->getThreadLocalCluster("batched_cluster"));

    Mock::VerifyAndClearExpectations(&factory_.tls_);
    // Direct drainConnections must flush the queued cluster add first (1st broadcast) and then
    // post the drain (2nd broadcast).
    EXPECT_CALL(factory_.tls_, runOnAllThreads(_)).Times(2);
    cluster_manager_->drainConnections("batched_cluster", [](const Host&) { return true; });
    EXPECT_NE(nullptr, cluster_manager_->getThreadLocalCluster("batched_cluster"));

    Mock::VerifyAndClearExpectations(&factory_.tls_);
    // Queue is now empty, so closing the batch emits no extra broadcast.
    EXPECT_CALL(factory_.tls_, runOnAllThreads(_)).Times(0);
  }
}

} // namespace
} // namespace Upstream
} // namespace Envoy
