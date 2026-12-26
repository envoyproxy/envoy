#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/trace/v3/http_tracer.pb.h"
#include "envoy/config/trace/v3/opentelemetry.pb.h"
#include "envoy/config/trace/v3/zipkin.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.validate.h"
#include "envoy/extensions/http/header_validators/envoy_default/v3/header_validator.pb.h"
#include "envoy/extensions/http/header_validators/envoy_default/v3/header_validator.pb.validate.h"
#include "envoy/http/header_validator_factory.h"
#include "envoy/server/request_id_extension_config.h"
#include "envoy/type/v3/percent.pb.h"

#include "source/common/common/random_generator.h"
#include "source/common/http/conn_manager_utility.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/utility.h"
#include "source/extensions/filters/network/http_connection_manager/config.h"
#include "source/extensions/request_id/uuid/config.h"

#include "test/common/http/header_formatter_test_utils.h"
#include "test/extensions/filters/network/http_connection_manager/config.pb.h"
#include "test/extensions/filters/network/http_connection_manager/config.pb.validate.h"
#include "test/extensions/filters/network/http_connection_manager/config_test_base.h"
#include "test/mocks/common.h"
#include "test/mocks/config/mocks.h"
#include "test/mocks/http/header_validator.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/router/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/server/factory_context.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/test_common/logging.h"
#include "test/test_common/registry.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using ::Envoy::StatusHelpers::HasStatus;
using ::Envoy::StatusHelpers::IsOk;
using testing::_;
using testing::An;
using testing::AnyNumber;
using testing::ByMove;
using testing::Eq;
using ::testing::Not;
using testing::NotNull;
using testing::Pointee;
using testing::Ref;
using testing::Return;
using testing::StrictMock;
using testing::WhenDynamicCastTo;

using testing::Contains;
using testing::Key;
using testing::UnorderedElementsAre;

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace HttpConnectionManager {
namespace {

TEST_F(HttpConnectionManagerConfigTest, ValidateFail) {
  EXPECT_THROW(
      HttpConnectionManagerFilterConfigFactory()
          .createFilterFactoryFromProto(envoy::extensions::filters::network::
                                            http_connection_manager::v3::HttpConnectionManager(),
                                        context_)
          .IgnoreError(),
      ProtoValidationException);
}

TEST_F(HttpConnectionManagerConfigTest, InvalidFilterName) {
  const std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: foo
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(createHttpConnectionManagerConfig(yaml_string), EnvoyException,
                            "Didn't find a registered implementation for 'foo' with type URL: ''");
}

TEST_F(HttpConnectionManagerConfigTest, InvalidServerName) {
  const std::string yaml_string = R"EOF(
server_name: >
  foo
route_config:
  name: local_route
stat_prefix: router
  )EOF";

  EXPECT_THROW(createHttpConnectionManagerConfig(yaml_string), ProtoValidationException);
}

TEST_F(HttpConnectionManagerConfigTest, RouterInverted) {
  const std::string yaml_string = R"EOF(
codec_type: http1
server_name: foo
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
- name: health_check
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.health_check.v3.HealthCheck
    pass_through_mode: false
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "Error: terminal filter named envoy.filters.http.router of type envoy.filters.http.router "
      "must be the last filter in a http filter chain.");
}

TEST_F(HttpConnectionManagerConfigTest, NonTerminalFilter) {
  const std::string yaml_string = R"EOF(
codec_type: http1
server_name: foo
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: health_check
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.health_check.v3.HealthCheck
    pass_through_mode: false
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(createHttpConnectionManagerConfig(yaml_string), EnvoyException,
                            "Error: non-terminal filter named health_check of type "
                            "envoy.filters.http.health_check is the last filter in a http filter "
                            "chain.");
}

TEST_F(HttpConnectionManagerConfigTest, NonXdsTpRouteWithoutConfigSource) {
  const std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: router
rds:
  route_config_name: route1
http_filters:
- name: foo
  )EOF";

  EXPECT_THROW_WITH_REGEX(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "An RDS config must have either a 'config_source' or an xDS-TP based 'route_config_name'");
}

TEST_F(HttpConnectionManagerConfigTest, MiscConfig) {
  const std::string yaml_string = R"EOF(
codec_type: http1
server_name: foo
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
tracing:
  max_path_tag_length: 128
http_filters:
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  EXPECT_EQ(128, config.tracingConfig()->max_path_tag_length_);
  EXPECT_EQ(*context_.server_factory_context_.local_info_.address_, config.localAddress());
  EXPECT_EQ("foo", config.serverName());
  EXPECT_EQ(HttpConnectionManagerConfig::HttpConnectionManagerProto::OVERWRITE,
            config.serverHeaderTransformation());
  EXPECT_EQ(5 * 60 * 1000, config.streamIdleTimeout().count());
  EXPECT_FALSE(config.streamErrorOnInvalidHttpMessaging());
}

TEST_F(HttpConnectionManagerConfigTest, Http3Configured) {
  const std::string yaml_string = R"EOF(
codec_type: http3
server_name: foo
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

#ifdef ENVOY_ENABLE_QUIC
  {
    EXPECT_CALL(context_.listener_info_, isQuic()).WillOnce(Return(false));

    EXPECT_THROW_WITH_MESSAGE(createHttpConnectionManagerConfig(yaml_string), EnvoyException,
                              "HTTP/3 codec configured on non-QUIC listener.");
  }
  {
    creation_status_ = absl::OkStatus();
    EXPECT_CALL(context_.listener_info_, isQuic()).WillOnce(Return(true));
    HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                       date_provider_, route_config_provider_manager_,
                                       &scoped_routes_config_provider_manager_, tracer_manager_,
                                       *filter_config_provider_manager_, creation_status_);
    ASSERT_OK(creation_status_);
  }
#else
  EXPECT_THROW_WITH_MESSAGE(createHttpConnectionManagerConfig(yaml_string), EnvoyException,
                            "HTTP3 configured but not enabled in the build.");
#endif
}

TEST_F(HttpConnectionManagerConfigTest, Http3HalfConfigured) {
  const std::string yaml_string = R"EOF(
codec_type: http1
server_name: foo
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(context_.listener_info_, isQuic()).WillOnce(Return(true));

  EXPECT_THROW_WITH_MESSAGE(createHttpConnectionManagerConfig(yaml_string), EnvoyException,
                            "Non-HTTP/3 codec configured on QUIC listener.");
}

// A stateful header formatter that rejects its configuration must fail listener config creation
// rather than leaving the connection manager with silently defaulted HTTP/1 settings.
TEST_F(HttpConnectionManagerConfigTest, StatefulFormatterCreationFailureIsPropagated) {
  Http::RejectingStatefulFormatterFactoryConfig factory;
  Registry::InjectFactory<Http::StatefulHeaderKeyFormatterFactoryConfig> registered(factory);

  const std::string yaml_string = fmt::format(R"EOF(
codec_type: http1
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_protocol_options:
  header_key_format:
    stateful_formatter:
      name: {}
      typed_config:
        "@type": type.googleapis.com/google.protobuf.StringValue
http_filters:
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF",
                                              Http::RejectingStatefulFormatterFactoryConfig::kName);

  [[maybe_unused]] HttpConnectionManagerConfig config(
      parseHttpConnectionManagerFromYaml(yaml_string), context_, date_provider_,
      route_config_provider_manager_, &scoped_routes_config_provider_manager_, tracer_manager_,
      *filter_config_provider_manager_, creation_status_);
  EXPECT_THAT(creation_status_,
              HasStatus(absl::StatusCode::kInvalidArgument,
                        Eq(Http::RejectingStatefulFormatterFactoryConfig::kError)));
}

TEST_F(HttpConnectionManagerConfigTest, TracingNotEnabledAndNoTracingConfigInBootstrap) {
  const std::string yaml_string = R"EOF(
codec_type: http1
server_name: foo
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  // When tracing is not enabled on a given "envoy.filters.network.http_connection_manager" filter,
  // there is no reason to obtain an actual Tracer.
  EXPECT_CALL(tracer_manager_, getOrCreateTracer(_)).Times(0);

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  // By default, tracer must be a null object (Tracing::NullTracer) rather than nullptr.
  EXPECT_THAT(config.tracer().get(), WhenDynamicCastTo<Tracing::NullTracer*>(NotNull()));
}

TEST_F(HttpConnectionManagerConfigTest, TracingNotEnabledWhileThereIsTracingConfigInBootstrap) {
  const std::string yaml_string = R"EOF(
codec_type: http1
server_name: foo
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  // Simulate tracer provider configuration in the bootstrap config.
  envoy::config::trace::v3::Tracing tracing_config;
  tracing_config.mutable_http()->set_name("zipkin");
  std::ignore = tracing_config.mutable_http()->mutable_typed_config()->PackFrom(
      envoy::config::trace::v3::ZipkinConfig{});
  context_.server_factory_context_.http_context_.setDefaultTracingConfig(tracing_config);

  // When tracing is not enabled on a given "envoy.filters.network.http_connection_manager" filter,
  // there is no reason to obtain an actual Tracer.
  EXPECT_CALL(tracer_manager_, getOrCreateTracer(_)).Times(0);

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  // Even though tracer provider is configured in the bootstrap config, a given filter instance
  // should not have a tracer associated with it.

  // By default, tracer must be a null object (Tracing::NullTracer) rather than nullptr.
  EXPECT_THAT(config.tracer().get(), WhenDynamicCastTo<Tracing::NullTracer*>(NotNull()));
}

TEST_F(HttpConnectionManagerConfigTest, TracingIsEnabledWhileThereIsNoTracingConfigInBootstrap) {
  const std::string yaml_string = R"EOF(
codec_type: http1
server_name: foo
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
tracing: {} # notice that tracing is enabled
http_filters:
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  // When tracing is enabled on a given "envoy.filters.network.http_connection_manager" filter,
  // an actual Tracer must be obtained from the HttpTracerManager.
  EXPECT_CALL(tracer_manager_, getOrCreateTracer(nullptr)).WillOnce(Return(tracer_));

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  // Actual Tracer must be obtained from the HttpTracerManager.
  EXPECT_THAT(config.tracer(), Eq(tracer_));
}

TEST_F(HttpConnectionManagerConfigTest, TracingIsEnabledAndThereIsTracingConfigInBootstrap) {
  const std::string yaml_string = R"EOF(
codec_type: http1
server_name: foo
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
tracing: {} # notice that tracing is enabled
http_filters:
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  // Simulate tracer provider configuration in the bootstrap config.
  envoy::config::trace::v3::Tracing tracing_config;
  tracing_config.mutable_http()->set_name("zipkin");
  std::ignore = tracing_config.mutable_http()->mutable_typed_config()->PackFrom(
      envoy::config::trace::v3::ZipkinConfig{});
  context_.server_factory_context_.http_context_.setDefaultTracingConfig(tracing_config);

  // When tracing is enabled on a given "envoy.filters.network.http_connection_manager" filter,
  // an actual Tracer must be obtained from the HttpTracerManager.
  EXPECT_CALL(tracer_manager_, getOrCreateTracer(Pointee(ProtoEq(tracing_config.http()))))
      .WillOnce(Return(tracer_));

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  // Actual Tracer must be obtained from the HttpTracerManager.
  EXPECT_THAT(config.tracer(), Eq(tracer_));
}

TEST_F(HttpConnectionManagerConfigTest, TracingIsEnabledAndThereIsInlinedTracerProvider) {
  const std::string yaml_string = R"EOF(
codec_type: http1
server_name: foo
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
tracing:
  max_path_tag_length: 128
  provider:                # notice inlined tracing provider configuration
    name: zipkin
    typed_config:
      "@type": type.googleapis.com/envoy.config.trace.v3.ZipkinConfig
      collector_cluster: zipkin
      collector_endpoint: "/api/v2/spans"
      collector_endpoint_version: HTTP_JSON
http_filters:
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  // Simulate tracer provider configuration in the bootstrap config.
  envoy::config::trace::v3::Tracing bootstrap_tracing_config;
  bootstrap_tracing_config.mutable_http()->set_name("opentelemetry");
  std::ignore = bootstrap_tracing_config.mutable_http()->mutable_typed_config()->PackFrom(
      envoy::config::trace::v3::OpenTelemetryConfig{});
  context_.server_factory_context_.http_context_.setDefaultTracingConfig(bootstrap_tracing_config);

  // Set up expected tracer provider configuration.
  envoy::config::trace::v3::Tracing_Http inlined_tracing_config;
  inlined_tracing_config.set_name("zipkin");
  envoy::config::trace::v3::ZipkinConfig zipkin_config;
  zipkin_config.set_collector_cluster("zipkin");
  zipkin_config.set_collector_endpoint("/api/v2/spans");
  zipkin_config.set_collector_endpoint_version(envoy::config::trace::v3::ZipkinConfig::HTTP_JSON);
  std::ignore = inlined_tracing_config.mutable_typed_config()->PackFrom(zipkin_config);

  // When tracing is enabled on a given "envoy.filters.network.http_connection_manager" filter,
  // an actual Tracer must be obtained from the HttpTracerManager.
  // Expect inlined tracer provider configuration to take precedence over bootstrap configuration.
  EXPECT_CALL(tracer_manager_, getOrCreateTracer(Pointee(ProtoEq(inlined_tracing_config))))
      .WillOnce(Return(tracer_));

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  // Actual Tracer must be obtained from the HttpTracerManager.
  EXPECT_THAT(config.tracer(), Eq(tracer_));
}

TEST_F(HttpConnectionManagerConfigTest, TracingCustomTagsConfig) {
  const std::string yaml_string = R"EOF(
stat_prefix: router
route_config:
  name: local_route
tracing:
  custom_tags:
  - tag: ltag
    literal:
      value: lvalue
  - tag: etag
    environment:
      name: E_TAG
  - tag: rtag
    request_header:
      name: X-Tag
  - tag: mtag
    metadata:
      kind: { request: {} }
      metadata_key:
        key: com.bar.foo
        path: [ { key: xx }, { key: yy } ]
  )EOF";
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  std::vector<std::string> custom_tags{"ltag", "etag", "rtag", "mtag"};
  const Tracing::CustomTagMap& custom_tag_map = config.tracingConfig()->custom_tags_;
  for (const std::string& custom_tag : custom_tags) {
    EXPECT_THAT(custom_tag_map, Contains(Key(custom_tag)));
  }
}

TEST_F(HttpConnectionManagerConfigTest, SamplingDefault) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  internal_address_config:
    unix_sockets: true
  route_config:
    name: local_route
  tracing: {}
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  EXPECT_EQ(100, config.tracingConfig()->client_sampling_.numerator());
  EXPECT_EQ(Tracing::DefaultMaxPathTagLength, config.tracingConfig()->max_path_tag_length_);
  EXPECT_EQ(envoy::type::v3::FractionalPercent::HUNDRED,
            config.tracingConfig()->client_sampling_.denominator());
  EXPECT_EQ(10000, config.tracingConfig()->random_sampling_.numerator());
  EXPECT_EQ(envoy::type::v3::FractionalPercent::TEN_THOUSAND,
            config.tracingConfig()->random_sampling_.denominator());
  EXPECT_EQ(10000, config.tracingConfig()->overall_sampling_.numerator());
  EXPECT_EQ(envoy::type::v3::FractionalPercent::TEN_THOUSAND,
            config.tracingConfig()->overall_sampling_.denominator());
}

TEST_F(HttpConnectionManagerConfigTest, SamplingConfigured) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  internal_address_config:
    unix_sockets: true
  route_config:
    name: local_route
  tracing:
    client_sampling:
      value: 1
    random_sampling:
      value: 2
    overall_sampling:
      value: 3
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  EXPECT_EQ(1, config.tracingConfig()->client_sampling_.numerator());
  EXPECT_EQ(envoy::type::v3::FractionalPercent::HUNDRED,
            config.tracingConfig()->client_sampling_.denominator());
  EXPECT_EQ(200, config.tracingConfig()->random_sampling_.numerator());
  EXPECT_EQ(envoy::type::v3::FractionalPercent::TEN_THOUSAND,
            config.tracingConfig()->random_sampling_.denominator());
  EXPECT_EQ(300, config.tracingConfig()->overall_sampling_.numerator());
  EXPECT_EQ(envoy::type::v3::FractionalPercent::TEN_THOUSAND,
            config.tracingConfig()->overall_sampling_.denominator());
}

TEST_F(HttpConnectionManagerConfigTest, FractionalSamplingConfigured) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  internal_address_config:
    unix_sockets: true
  route_config:
    name: local_route
  tracing:
    client_sampling:
      value: 0.1
    random_sampling:
      value: 0.2
    overall_sampling:
      value: 0.3
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  EXPECT_EQ(0, config.tracingConfig()->client_sampling_.numerator());
  EXPECT_EQ(envoy::type::v3::FractionalPercent::HUNDRED,
            config.tracingConfig()->client_sampling_.denominator());
  EXPECT_EQ(20, config.tracingConfig()->random_sampling_.numerator());
  EXPECT_EQ(envoy::type::v3::FractionalPercent::TEN_THOUSAND,
            config.tracingConfig()->random_sampling_.denominator());
  EXPECT_EQ(30, config.tracingConfig()->overall_sampling_.numerator());
  EXPECT_EQ(envoy::type::v3::FractionalPercent::TEN_THOUSAND,
            config.tracingConfig()->overall_sampling_.denominator());
}

TEST_F(HttpConnectionManagerConfigTest, OverallSampling) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  internal_address_config:
    unix_sockets: true
  route_config:
    name: local_route
  tracing:
    client_sampling:
      value: 0.1
    random_sampling:
      value: 0.1
    overall_sampling:
      value: 0.1
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
 )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  Stats::TestUtil::TestStore store;
  Api::ApiPtr api = Api::createApiForTest(store);

  Event::MockDispatcher dispatcher;
  NiceMock<ThreadLocal::MockInstance> tls;
  Random::MockRandomGenerator generator;
  envoy::config::bootstrap::v3::LayeredRuntime runtime_config;
  NiceMock<LocalInfo::MockLocalInfo> local_info;
  NiceMock<ProtobufMessage::MockValidationVisitor> validation_visitor;
  absl::StatusOr<std::unique_ptr<Runtime::LoaderImpl>> loader = Runtime::LoaderImpl::create(
      dispatcher, tls, runtime_config, local_info, store, generator, validation_visitor, *api);
  ASSERT_OK(loader);

  int sampled_count = 0;
  NiceMock<Router::MockRoute> route;
  Envoy::Random::RandomGeneratorImpl rand;
  for (int i = 0; i < 1000000; i++) {
    Envoy::Http::TestRequestHeaderMapImpl header{{"x-request-id", rand.uuid()}};
    config.requestIDExtension()->setTraceReason(header, Envoy::Tracing::Reason::Sampling);
    auto reason = Envoy::Http::ConnectionManagerUtility::mutateTracingRequestHeader(
        header, *loader.value(), config, &route);
    if (reason == Envoy::Tracing::Reason::Sampling) {
      sampled_count++;
    }
  }

  EXPECT_LE(800, sampled_count);
  EXPECT_GE(1200, sampled_count);
}

TEST_F(HttpConnectionManagerConfigTest, DisableTraceContextPropagationDefault) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  tracing: {}
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  // By default, trace context propagation is enabled (no_context_propagation is false)
  EXPECT_FALSE(config.tracingConfig()->noContextPropagation());
}

TEST_F(HttpConnectionManagerConfigTest, DisableTraceContextPropagationEnabled) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  tracing:
    no_context_propagation: true
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  // Trace context propagation is disabled when the flag is set to true
  EXPECT_TRUE(config.tracingConfig()->noContextPropagation());
}

TEST_F(HttpConnectionManagerConfigTest, DisableTraceContextPropagationExplicitFalse) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  tracing:
    no_context_propagation: false
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  // Trace context propagation is enabled when the flag is explicitly set to false
  EXPECT_FALSE(config.tracingConfig()->noContextPropagation());
}

TEST_F(HttpConnectionManagerConfigTest, UnixSocketInternalAddress) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  internal_address_config:
    unix_sockets: true
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  auto unix_address = *Network::Address::PipeInstance::create("/foo");
  Network::Address::Ipv4Instance internalIpAddress{"127.0.0.1", 0, nullptr};
  Network::Address::Ipv4Instance externalIpAddress{"12.0.0.1", 0, nullptr};
  EXPECT_TRUE(config.internalAddressConfig().isInternalAddress(*unix_address));
  EXPECT_TRUE(config.internalAddressConfig().isInternalAddress(internalIpAddress));
  EXPECT_FALSE(config.internalAddressConfig().isInternalAddress(externalIpAddress));
}

TEST_F(HttpConnectionManagerConfigTest, DefaultInternalAddress) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  // Envoy no longer considers RFC1918 IP addresses to be internal if runtime guard is enabled.
  Network::Address::Ipv4Instance default_ip_address{"10.48.179.130", 0, nullptr};
  EXPECT_FALSE(config.internalAddressConfig().isInternalAddress(default_ip_address));
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_FALSE(config.isOverloadExempt(Http::TestRequestHeaderMapImpl{}, stream_info));
}

TEST_F(HttpConnectionManagerConfigTest, CidrRangeBasedInternalAddress) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  internal_address_config:
    unix_sockets: false
    cidr_ranges:
    - address_prefix: 100.64.0.0
      prefix_len: 10
    - address_prefix: 50.20.0.0
      prefix_len: 20
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  Network::Address::Ipv4Instance first_internal_ip_address{"100.64.0.10", 0, nullptr};
  Network::Address::Ipv4Instance second_internal_ip_address{"50.20.0.5", 0, nullptr};
  // This address is in the list of acceptable addresses (based on RFC1918) when the new config is
  // unset. However test is verifying that it doesn't match now because of provided cidr_ranges
  // config.
  Network::Address::Ipv4Instance default_ip_address{"10.48.179.130", 0, nullptr};
  Network::Address::Ipv4Instance external_ip_address{"90.60.0.10", 0, nullptr};
  // This test validates that unix address is not treated as internal since unix_sockets is set to
  // false.
  auto unix_address = *Network::Address::PipeInstance::create("/foo");
  EXPECT_TRUE(config.internalAddressConfig().isInternalAddress(first_internal_ip_address));
  EXPECT_TRUE(config.internalAddressConfig().isInternalAddress(second_internal_ip_address));
  EXPECT_FALSE(config.internalAddressConfig().isInternalAddress(default_ip_address));
  EXPECT_FALSE(config.internalAddressConfig().isInternalAddress(external_ip_address));
  EXPECT_FALSE(config.internalAddressConfig().isInternalAddress(*unix_address));
}

class OverloadExemptionConfigTest : public HttpConnectionManagerConfigTest {
protected:
  void initialize(absl::string_view matcher_yaml) {
    xds::type::matcher::v3::Matcher matcher;
    TestUtility::loadFromYaml(std::string(matcher_yaml), matcher);
    initialize(matcher);
  }

  void initialize(const xds::type::matcher::v3::Matcher& matcher) {
    auto proto = parseHttpConnectionManagerFromYaml(R"EOF(
      stat_prefix: ingress_http
      route_config:
        name: local_route
      http_filters:
      - name: envoy.filters.http.router
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
    )EOF");
    *proto.mutable_overload_exemption_matcher() = matcher;
    TestUtility::validate(proto);
    config_ = std::make_unique<HttpConnectionManagerConfig>(
        proto, context_, date_provider_, route_config_provider_manager_,
        &scoped_routes_config_provider_manager_, tracer_manager_, *filter_config_provider_manager_,
        creation_status_);
  }

  // Wraps a predicate in a list matcher whose only action is BypassOverload.
  void initializeWithPredicate(absl::string_view predicate_yaml) {
    xds::type::matcher::v3::Matcher matcher;
    auto* field_matcher = matcher.mutable_matcher_list()->add_matchers();
    TestUtility::loadFromYaml(std::string(predicate_yaml), *field_matcher->mutable_predicate());
    auto* action = field_matcher->mutable_on_match()->mutable_action();
    action->set_name("bypass_overload");
    ASSERT_TRUE(action->mutable_typed_config()->PackFrom(
        HttpConnectionManagerConfig::HttpConnectionManagerProto::BypassOverload()));
    initialize(matcher);
  }

  bool isExempt(const Http::RequestHeaderMap& headers) {
    return config_->isOverloadExempt(headers, stream_info_);
  }

  void setDirectRemoteAddress(Network::Address::InstanceConstSharedPtr address) {
    stream_info_.downstream_connection_info_provider_->setDirectRemoteAddressForTest(
        std::move(address));
  }

  std::unique_ptr<HttpConnectionManagerConfig> config_;
  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
};

TEST_F(OverloadExemptionConfigTest, HeaderAndDirectSource) {
  initializeWithPredicate(R"EOF(
    and_matcher:
      predicate:
      - single_predicate:
          input:
            name: envoy.matching.inputs.direct_source_ip
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DirectSourceIPInput
          value_match:
            exact: 127.0.0.1
      - single_predicate:
          input:
            name: envoy.matching.inputs.request_headers
            typed_config:
              "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
              header_name: x-health-probe
          value_match:
            exact: "true"
  )EOF");
  ASSERT_OK(creation_status_);
  // A rewritten remote address must not turn an untrusted direct peer into a trusted one.
  stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1"));
  for (const auto& direct_ip : {"127.0.0.1", "192.0.2.1"}) {
    setDirectRemoteAddress(std::make_shared<Network::Address::Ipv4Instance>(direct_ip));
    for (const auto& header_value : {"true", "false"}) {
      EXPECT_EQ(std::string(direct_ip) == "127.0.0.1" && std::string(header_value) == "true",
                isExempt(Http::TestRequestHeaderMapImpl{{"x-health-probe", header_value}}));
    }
    EXPECT_FALSE(isExempt(Http::TestRequestHeaderMapImpl{}));
  }
}

TEST_F(OverloadExemptionConfigTest, ExactMatchMapOnDirectSourceIp) {
  initialize(R"EOF(
    matcher_tree:
      input:
        name: envoy.matching.inputs.direct_source_ip
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.DirectSourceIPInput
      exact_match_map:
        map:
          "127.0.0.1":
            action:
              name: bypass_overload
              typed_config:
                "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.BypassOverload
          "::1":
            action:
              name: bypass_overload
              typed_config:
                "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.BypassOverload
  )EOF");
  ASSERT_OK(creation_status_);
  for (const auto& direct_ip : {"127.0.0.1", "::1", "192.0.2.1", "2001:db8::1"}) {
    setDirectRemoteAddress(Network::Utility::parseInternetAddressNoThrow(direct_ip));
    EXPECT_EQ(std::string(direct_ip) == "127.0.0.1" || std::string(direct_ip) == "::1",
              isExempt(Http::TestRequestHeaderMapImpl{}));
  }
  // A pipe peer has no IP, so the input has no value and nothing matches.
  setDirectRemoteAddress(*Network::Address::PipeInstance::create("/foo"));
  EXPECT_FALSE(isExempt(Http::TestRequestHeaderMapImpl{}));
}

TEST_F(OverloadExemptionConfigTest, HeaderOnly) {
  initializeWithPredicate(R"EOF(
    single_predicate:
      input:
        name: envoy.matching.inputs.request_headers
        typed_config:
          "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
          header_name: x-health-probe
      value_match:
        exact: "true"
  )EOF");
  ASSERT_OK(creation_status_);
  EXPECT_TRUE(isExempt(Http::TestRequestHeaderMapImpl{{"x-health-probe", "true"}}));
  EXPECT_FALSE(isExempt(Http::TestRequestHeaderMapImpl{}));
}

TEST_F(OverloadExemptionConfigTest, NotPredicate) {
  initializeWithPredicate(R"EOF(
    not_matcher:
      single_predicate:
        input:
          name: envoy.matching.inputs.request_headers
          typed_config:
            "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
            header_name: x-traffic-class
        value_match:
          exact: ordinary
  )EOF");
  ASSERT_OK(creation_status_);
  EXPECT_TRUE(isExempt(Http::TestRequestHeaderMapImpl{{"x-traffic-class", "probe"}}));
  EXPECT_FALSE(isExempt(Http::TestRequestHeaderMapImpl{{"x-traffic-class", "ordinary"}}));
}

TEST_F(OverloadExemptionConfigTest, OnNoMatchExemptsEverything) {
  initialize(R"EOF(
    on_no_match:
      action:
        name: bypass_overload
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.BypassOverload
  )EOF");
  ASSERT_OK(creation_status_);
  EXPECT_TRUE(isExempt(Http::TestRequestHeaderMapImpl{}));
}

TEST_F(OverloadExemptionConfigTest, EmptyMatcherExemptsNothing) {
  initialize("{}");
  ASSERT_OK(creation_status_);
  EXPECT_FALSE(isExempt(Http::TestRequestHeaderMapImpl{{"x-health-probe", "true"}}));
}

TEST_F(OverloadExemptionConfigTest, UnsupportedResponseHeaderInput) {
  initializeWithPredicate(R"EOF(
    single_predicate:
      input:
        name: envoy.matching.inputs.response_headers
        typed_config:
          "@type": type.googleapis.com/envoy.type.matcher.v3.HttpResponseHeaderMatchInput
          header_name: x-health-probe
      value_match:
        exact: "true"
  )EOF");
  EXPECT_THAT(creation_status_,
              HasStatus(absl::StatusCode::kInvalidArgument,
                        testing::HasSubstr("Unsupported HTTP overload exemption input: "
                                           "envoy.matching.inputs.response_headers")));
}

TEST_F(OverloadExemptionConfigTest, UnsupportedMatcherTreeInput) {
  initialize(R"EOF(
    matcher_tree:
      input:
        name: envoy.matching.inputs.response_headers
        typed_config:
          "@type": type.googleapis.com/envoy.type.matcher.v3.HttpResponseHeaderMatchInput
          header_name: x-health-probe
      exact_match_map:
        map:
          "true":
            action:
              name: bypass_overload
              typed_config:
                "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.BypassOverload
  )EOF");
  EXPECT_THAT(creation_status_,
              HasStatus(absl::StatusCode::kInvalidArgument,
                        testing::HasSubstr("Unsupported HTTP overload exemption input")));
}

TEST_F(OverloadExemptionConfigTest, KeepMatchingRejected) {
  initialize(R"EOF(
    on_no_match:
      keep_matching: true
      action:
        name: bypass_overload
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.BypassOverload
  )EOF");
  EXPECT_THAT(creation_status_,
              HasStatus(absl::StatusCode::kInvalidArgument,
                        testing::HasSubstr("keep_matching is not supported in this context")));
}

TEST_F(OverloadExemptionConfigTest, UnsupportedAction) {
  EXPECT_THROW_WITH_REGEX(initialize(R"EOF(
    on_no_match:
      action:
        name: forward_client_cert
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.ForwardClientCertConfig
          forward_client_cert_details: SANITIZE
  )EOF"),
                          EnvoyException, "Didn't find a registered implementation");
}

TEST_F(HttpConnectionManagerConfigTest, MaxRequestHeadersKbDefault) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(60, config.maxRequestHeadersKb());
}

TEST_F(HttpConnectionManagerConfigTest, MaxRequestHeadersKbConfigured) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  max_request_headers_kb: 16
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(16, config.maxRequestHeadersKb());
}

TEST_F(HttpConnectionManagerConfigTest, MaxRequestHeadersKbMaxConfigurable) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  max_request_headers_kb: 8192
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(8192, config.maxRequestHeadersKb());
}

TEST_F(HttpConnectionManagerConfigTest, MaxHeaderFieldSizeKbExceedsMaxRequestHeadersKb) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  max_request_headers_kb: 64
  http2_protocol_options:
    max_header_field_size_kb: 128
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(createHttpConnectionManagerConfig(yaml_string), EnvoyException,
                            "max_header_field_size_kb must not exceed max_request_headers_kb");
}

TEST_F(HttpConnectionManagerConfigTest, MaxRequestHeadersKbMaxConfiguredViaRuntime) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  ON_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
          getInteger("envoy.reloadable_features.max_request_headers_size_kb", 60))
      .WillByDefault(Return(9000));

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(9000, config.maxRequestHeadersKb());
}

TEST_F(HttpConnectionManagerConfigTest, MaxRequestHeadersCountMaxConfiguredViaRuntime) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  ON_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
          getInteger("envoy.reloadable_features.max_request_headers_count", _))
      .WillByDefault(Return(42));

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(42, config.maxRequestHeadersCount());
}

// Validated that an explicit zero stream idle timeout disables.
TEST_F(HttpConnectionManagerConfigTest, DisabledStreamIdleTimeout) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  stream_idle_timeout: 0s
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(0, config.streamIdleTimeout().count());
}

TEST_F(HttpConnectionManagerConfigTest, StreamIdleTimeoutDefault) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  // 5 minutes -> ms.
  EXPECT_EQ(5 * 60 * 1000, config.streamIdleTimeout().count());
}

// Tracks stream_idle_timeout. If neither stream_idle_timeout nor stream_flush_timeout are set,
// stream_flush_timeout should default to stream_idle_timeout's default.
TEST_F(HttpConnectionManagerConfigTest, StreamFlushTimeoutDefault) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  ASSERT_TRUE(config.streamFlushTimeout().has_value());
  // 5 minutes.
  EXPECT_EQ(5 * 60 * 1000, config.streamFlushTimeout().value().count());
}

// If stream_idle_timeout is set and stream_flush_timeout is not set, stream_flush_timeout should
// default to stream_idle_timeout.
TEST_F(HttpConnectionManagerConfigTest, StreamFlushTimeoutDefaultStreamIdleTimeoutSet) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  stream_idle_timeout: 10s
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  ASSERT_TRUE(config.streamFlushTimeout().has_value());
  // 10 seconds.
  EXPECT_EQ(10 * 1000, config.streamFlushTimeout().value().count());
}

// Validate that an explicit zero stream flush timeout disables it.
TEST_F(HttpConnectionManagerConfigTest, DisabledStreamFlushTimeout) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  stream_flush_timeout: 0s
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  ASSERT_TRUE(config.streamFlushTimeout().has_value());
  EXPECT_EQ(0, config.streamFlushTimeout().value().count());
}

// Validate that the flush timeout and idle timeout can be set independently.
TEST_F(HttpConnectionManagerConfigTest, StreamFlushTimeoutAndStreamIdleTimeoutSet) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  stream_idle_timeout: 10s
  stream_flush_timeout: 20s
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(10 * 1000, config.streamIdleTimeout().count());
  ASSERT_TRUE(config.streamFlushTimeout().has_value());
  EXPECT_EQ(20 * 1000, config.streamFlushTimeout().value().count());
}

// Validate max_connection_duration_jitter is parsed from common_http_protocol_options.
TEST_F(HttpConnectionManagerConfigTest, MaxConnectionDurationJitter) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  common_http_protocol_options:
    max_connection_duration: 10s
    max_connection_duration_jitter:
      value: 50.0
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  // With jitter configured (50%), each call returns a value in [10000, 15000].
  // The jittering is internal to the config; we observe it by sampling.
  for (int i = 0; i < 5; ++i) {
    const auto value = config.maxConnectionDuration().value().count();
    EXPECT_GE(value, 10000);
    EXPECT_LE(value, 15000);
  }
}

// Validate that max_connection_duration_jitter defaults to unset.
TEST_F(HttpConnectionManagerConfigTest, MaxConnectionDurationJitterDefault) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  common_http_protocol_options:
    max_connection_duration: 10s
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(10000, config.maxConnectionDuration().value().count());
}

// Validate drain_timeout_jitter is parsed from HCM config.
TEST_F(HttpConnectionManagerConfigTest, DrainTimeoutJitter) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  drain_timeout: 5s
  drain_timeout_jitter:
    value: 25.0
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  // With jitter configured (25%), each call returns a value in [5000, 6250].
  for (int i = 0; i < 5; ++i) {
    const auto value = config.drainTimeout().count();
    EXPECT_GE(value, 5000);
    EXPECT_LE(value, 6250);
  }
  EXPECT_EQ(5000, config.baseDrainTimeout().count());
}

// Validate that drain_timeout_jitter defaults to unset.
TEST_F(HttpConnectionManagerConfigTest, DrainTimeoutJitterDefault) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  // No jitter configured: drainTimeout() returns its base (default 5s).
  EXPECT_EQ(5000, config.drainTimeout().count());
  EXPECT_EQ(5000, config.baseDrainTimeout().count());
}

// Validate that idle_timeout set in common_http_protocol_options is used.
TEST_F(HttpConnectionManagerConfigTest, CommonHttpProtocolIdleTimeout) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  common_http_protocol_options:
    idle_timeout: 1s
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(1000, config.idleTimeout().value().count());
}

// Validate that idle_timeout defaults to 1h
TEST_F(HttpConnectionManagerConfigTest, CommonHttpProtocolIdleTimeoutDefault) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(std::chrono::hours(1), config.idleTimeout().value());
}

// Validate that idle_timeouts can be turned off
TEST_F(HttpConnectionManagerConfigTest, CommonHttpProtocolIdleTimeoutOff) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  common_http_protocol_options:
    idle_timeout: 0s
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_FALSE(config.idleTimeout().has_value());
}

// Check that the default max request header count is 100.
TEST_F(HttpConnectionManagerConfigTest, DefaultMaxRequestHeaderCount) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(100, config.maxRequestHeadersCount());
}

// Check that max request header count is configured.
TEST_F(HttpConnectionManagerConfigTest, MaxRequestHeaderCountConfigurable) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  common_http_protocol_options:
    max_headers_count: 200
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(200, config.maxRequestHeadersCount());
}

// Check that max response header size is invalid on HCM.
TEST_F(HttpConnectionManagerConfigTest, MaxResponseHeaderKbInvalid) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  common_http_protocol_options:
    max_response_headers_kb: 200
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  EXPECT_THAT(creation_status_, Not(IsOk()));
}

// Checking that default max_requests_per_connection is 0.
TEST_F(HttpConnectionManagerConfigTest, DefaultMaxRequestPerConnection) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(0, config.maxRequestsPerConnection());
}

// Check that max_requests_per_connection is configured.
TEST_F(HttpConnectionManagerConfigTest, MaxRequestPerConnectionConfigurable) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  common_http_protocol_options:
    max_requests_per_connection: 5
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(5, config.maxRequestsPerConnection());
}

TEST_F(HttpConnectionManagerConfigTest, ServerOverwrite) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  server_header_transformation: OVERWRITE
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<uint64_t>()))
      .WillRepeatedly(Invoke(&context_.server_factory_context_.runtime_loader_.snapshot_,
                             &Runtime::MockSnapshot::featureEnabledDefault));
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(HttpConnectionManagerConfig::HttpConnectionManagerProto::OVERWRITE,
            config.serverHeaderTransformation());
}

TEST_F(HttpConnectionManagerConfigTest, ServerAppendIfAbsent) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  server_header_transformation: APPEND_IF_ABSENT
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<uint64_t>()))
      .WillRepeatedly(Invoke(&context_.server_factory_context_.runtime_loader_.snapshot_,
                             &Runtime::MockSnapshot::featureEnabledDefault));
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(HttpConnectionManagerConfig::HttpConnectionManagerProto::APPEND_IF_ABSENT,
            config.serverHeaderTransformation());
}

TEST_F(HttpConnectionManagerConfigTest, ServerPassThrough) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  server_header_transformation: PASS_THROUGH
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<uint64_t>()))
      .WillRepeatedly(Invoke(&context_.server_factory_context_.runtime_loader_.snapshot_,
                             &Runtime::MockSnapshot::featureEnabledDefault));
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(HttpConnectionManagerConfig::HttpConnectionManagerProto::PASS_THROUGH,
            config.serverHeaderTransformation());
}

TEST_F(HttpConnectionManagerConfigTest, SchemeOverwrite) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  scheme_header_transformation:
    scheme_to_overwrite: http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<uint64_t>()))
      .WillRepeatedly(Invoke(&context_.server_factory_context_.runtime_loader_.snapshot_,
                             &Runtime::MockSnapshot::featureEnabledDefault));
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(config.schemeToSet(), "http");
}

// Validated that by default we don't use the upstream transport when determining the scheme.
TEST_F(HttpConnectionManagerConfigTest, SchemeMatchUpstreamDefault) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<uint64_t>()))
      .WillRepeatedly(Invoke(&context_.server_factory_context_.runtime_loader_.snapshot_,
                             &Runtime::MockSnapshot::featureEnabledDefault));
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  ASSERT_FALSE(config.shouldSchemeMatchUpstream());
}

// Validated that when configured, we use the transport when determining the scheme.
TEST_F(HttpConnectionManagerConfigTest, SchemeMatchUpsreamTrue) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  scheme_header_transformation:
    match_upstream: true
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<uint64_t>()))
      .WillRepeatedly(Invoke(&context_.server_factory_context_.runtime_loader_.snapshot_,
                             &Runtime::MockSnapshot::featureEnabledDefault));
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  ASSERT_TRUE(config.shouldSchemeMatchUpstream());
}

// Validated that when explicitly set false, we don't use the transport when determining the scheme.
TEST_F(HttpConnectionManagerConfigTest, SchemeMatchUpstreamFalse) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  scheme_header_transformation:
    match_upstream: false
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<uint64_t>()))
      .WillRepeatedly(Invoke(&context_.server_factory_context_.runtime_loader_.snapshot_,
                             &Runtime::MockSnapshot::featureEnabledDefault));
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  ASSERT_FALSE(config.shouldSchemeMatchUpstream());
}

// Validated that when configured and scheme_to_overwrite is set, we use scheme_to_overwrite.
TEST_F(HttpConnectionManagerConfigTest, SchemeMatchUpstreamAndSchemeToOverwriteIsSet) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  scheme_header_transformation:
    scheme_to_overwrite: https
    match_upstream: true
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<uint64_t>()))
      .WillRepeatedly(Invoke(&context_.server_factory_context_.runtime_loader_.snapshot_,
                             &Runtime::MockSnapshot::featureEnabledDefault));
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(config.schemeToSet(), "https");
  ASSERT_FALSE(config.shouldSchemeMatchUpstream());
  EXPECT_LOG_CONTAINS("warn",
                      "match_upstream and scheme_to_overwrite both set, using scheme_to_overwrite",
                      createHttpConnectionManagerConfig(yaml_string));
}

// Validated that by default we don't normalize paths
// unless set build flag path_normalization_by_default=true
TEST_F(HttpConnectionManagerConfigTest, NormalizePathDefault) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<uint64_t>()))
      .WillRepeatedly(Invoke(&context_.server_factory_context_.runtime_loader_.snapshot_,
                             &Runtime::MockSnapshot::featureEnabledDefault));
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
#ifdef ENVOY_NORMALIZE_PATH_BY_DEFAULT
  EXPECT_TRUE(config.shouldNormalizePath());
#else
  EXPECT_FALSE(config.shouldNormalizePath());
#endif
}

// Validated that we normalize paths with runtime override when not specified.
TEST_F(HttpConnectionManagerConfigTest, NormalizePathRuntime) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<uint64_t>()))
      .WillRepeatedly(Invoke(&context_.server_factory_context_.runtime_loader_.snapshot_,
                             &Runtime::MockSnapshot::featureEnabledDefault));
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled("http_connection_manager.normalize_path", An<uint64_t>()))
      .WillOnce(Return(true));
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_TRUE(config.shouldNormalizePath());
}

// Validated that when configured, we normalize paths, ignoring runtime.
TEST_F(HttpConnectionManagerConfigTest, NormalizePathTrue) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  normalize_path: true
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<uint64_t>()))
      .WillRepeatedly(Invoke(&context_.server_factory_context_.runtime_loader_.snapshot_,
                             &Runtime::MockSnapshot::featureEnabledDefault));
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled("http_connection_manager.normalize_path", An<uint64_t>()))
      .Times(0);
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_TRUE(config.shouldNormalizePath());
}

// Validated that when explicitly set false, we don't normalize, ignoring runtime.
TEST_F(HttpConnectionManagerConfigTest, NormalizePathFalse) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  normalize_path: false
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<uint64_t>()))
      .WillRepeatedly(Invoke(&context_.server_factory_context_.runtime_loader_.snapshot_,
                             &Runtime::MockSnapshot::featureEnabledDefault));
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled("http_connection_manager.normalize_path", An<uint64_t>()))
      .Times(0);
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_FALSE(config.shouldNormalizePath());
}

// Validated that by default we don't merge slashes.
TEST_F(HttpConnectionManagerConfigTest, MergeSlashesDefault) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_FALSE(config.shouldMergeSlashes());
}

// Validated that when configured, we merge slashes.
TEST_F(HttpConnectionManagerConfigTest, MergeSlashesTrue) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  merge_slashes: true
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_TRUE(config.shouldMergeSlashes());
}

// Validated that when explicitly set false, we don't merge slashes.
TEST_F(HttpConnectionManagerConfigTest, MergeSlashesFalse) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  merge_slashes: false
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_FALSE(config.shouldMergeSlashes());
}

// Validated that by default we don't remove port.
TEST_F(HttpConnectionManagerConfigTest, RemovePortDefault) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(Http::StripPortType::None, config.stripPortType());
}

// Validated that when configured, we remove port.
TEST_F(HttpConnectionManagerConfigTest, RemovePortTrue) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  strip_matching_host_port: true
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(Http::StripPortType::MatchingHost, config.stripPortType());
}

// Validated that when both strip options are configured, we throw exception.
TEST_F(HttpConnectionManagerConfigTest, BothStripOptionsAreSet) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  strip_matching_host_port: true
  strip_any_host_port: true
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "Error: Only one of `strip_matching_host_port` or `strip_any_host_port` can be set.");
}

// Validated that when explicitly set false, we don't remove port.
TEST_F(HttpConnectionManagerConfigTest, RemovePortFalse) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  strip_matching_host_port: false
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(Http::StripPortType::None, config.stripPortType());
}

// Validated that when configured, we remove any port.
TEST_F(HttpConnectionManagerConfigTest, RemoveAnyPortTrue) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  strip_any_host_port: true
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(Http::StripPortType::Any, config.stripPortType());
}

// Validated that when explicitly set false, we don't remove any port.
TEST_F(HttpConnectionManagerConfigTest, RemoveAnyPortFalse) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  strip_any_host_port: false
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(Http::StripPortType::None, config.stripPortType());
}

// Validated that by default we don't remove host's trailing dot.
TEST_F(HttpConnectionManagerConfigTest, RemoveTrailingDotDefault) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(false, config.shouldStripTrailingHostDot());
}

// Validated that when configured, we remove host's trailing dot.
TEST_F(HttpConnectionManagerConfigTest, RemoveTrailingDotTrue) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  strip_trailing_host_dot: true
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(true, config.shouldStripTrailingHostDot());
}

// Validated that when explicitly set false, then we don't remove trailing host dot.
TEST_F(HttpConnectionManagerConfigTest, RemoveTrailingDotFalse) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  strip_trailing_host_dot: false
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(false, config.shouldStripTrailingHostDot());
}

// Validated that route resolution stats are off by default.
TEST_F(HttpConnectionManagerConfigTest, RouteResolutionStatsDefault) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_FALSE(config.recordRouteResolutionStats());
}

// Validated that route resolution stats are enabled when configured.
TEST_F(HttpConnectionManagerConfigTest, RouteResolutionStatsEnabled) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  record_route_resolution_stats: true
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_TRUE(config.recordRouteResolutionStats());
}

// Validated that by default we allow requests with header names containing underscores.
TEST_F(HttpConnectionManagerConfigTest, HeadersWithUnderscoresAllowedByDefault) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(envoy::config::core::v3::HttpProtocolOptions::ALLOW,
            config.headersWithUnderscoresAction());
}

// Validated that when configured, we drop headers with underscores.
TEST_F(HttpConnectionManagerConfigTest, HeadersWithUnderscoresDroppedByConfig) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  common_http_protocol_options:
    headers_with_underscores_action: DROP_HEADER
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(envoy::config::core::v3::HttpProtocolOptions::DROP_HEADER,
            config.headersWithUnderscoresAction());
}

// Validated that when configured, we reject requests with header names containing underscores.
TEST_F(HttpConnectionManagerConfigTest, HeadersWithUnderscoresRequestRejectedByConfig) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  common_http_protocol_options:
    headers_with_underscores_action: REJECT_REQUEST
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(envoy::config::core::v3::HttpProtocolOptions::REJECT_REQUEST,
            config.headersWithUnderscoresAction());
}

TEST_F(HttpConnectionManagerConfigTest, ConfiguredRequestTimeout) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  request_timeout: 53s
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(53 * 1000, config.requestTimeout().count());
}

TEST_F(HttpConnectionManagerConfigTest, DisabledRequestTimeout) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  request_timeout: 0s
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(0, config.requestTimeout().count());
}

TEST_F(HttpConnectionManagerConfigTest, UnconfiguredRequestTimeout) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(0, config.requestTimeout().count());
}

TEST_F(HttpConnectionManagerConfigTest, SingleDateProvider) {
  const std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: encoder-decoder-buffer-filter
  typed_config:
    "@type": type.googleapis.com/test.integration.filters.EncoderDecoderBufferFilterConfig
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  context_.server_factory_context_.cluster_manager_.initializeClusters({"cluster"}, {});
  auto proto_config = parseHttpConnectionManagerFromYaml(yaml_string);
  HttpConnectionManagerFilterConfigFactory factory;
  // We expect a single slot allocation vs. multiple.
  EXPECT_CALL(context_.server_factory_context_.thread_local_, allocateSlot());
  Network::FilterFactoryCb cb1 =
      factory.createFilterFactoryFromProto(proto_config, context_).value();
  Network::FilterFactoryCb cb2 =
      factory.createFilterFactoryFromProto(proto_config, context_).value();
  EXPECT_TRUE(factory.isTerminalFilterByProto(proto_config, context_.serverFactoryContext()));
}

TEST_F(HttpConnectionManagerConfigTest, BadHttpConnectionMangerConfig) {
  std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: my_stat_prefix
route_config:
  virtual_hosts:
  - name: default
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: fake_cluster
filter:
- {}
  )EOF";

  EXPECT_THROW(parseHttpConnectionManagerFromYaml(yaml_string), EnvoyException);
}

TEST_F(HttpConnectionManagerConfigTest, FlushAccessLogOnNewRequest) {
  std::string base_yaml_string = R"EOF(
      codec_type: http1
      stat_prefix: my_stat_prefix
      route_config:
        virtual_hosts:
        - name: default
          domains:
          - "*"
          routes:
          - match:
              prefix: "/"
            route:
              cluster: fake_cluster
      http_filters:
      - name: envoy.filters.http.router
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
    )EOF";

  {
    HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(base_yaml_string),
                                       context_, date_provider_, route_config_provider_manager_,
                                       &scoped_routes_config_provider_manager_, tracer_manager_,
                                       *filter_config_provider_manager_, creation_status_);
    ASSERT_OK(creation_status_);

    EXPECT_FALSE(config.flushAccessLogOnNewRequest());
  }

  {
    std::string yaml_string = base_yaml_string + R"EOF(
      access_log_options:
        flush_access_log_on_new_request: false
    )EOF";

    HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                       date_provider_, route_config_provider_manager_,
                                       &scoped_routes_config_provider_manager_, tracer_manager_,
                                       *filter_config_provider_manager_, creation_status_);
    ASSERT_OK(creation_status_);

    EXPECT_FALSE(config.flushAccessLogOnNewRequest());
  }

  {
    std::string yaml_string = base_yaml_string + R"EOF(
      access_log_options:
        flush_access_log_on_new_request: true
    )EOF";

    HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                       date_provider_, route_config_provider_manager_,
                                       &scoped_routes_config_provider_manager_, tracer_manager_,
                                       *filter_config_provider_manager_, creation_status_);
    ASSERT_OK(creation_status_);

    EXPECT_TRUE(config.flushAccessLogOnNewRequest());
  }
}

TEST_F(HttpConnectionManagerConfigTest,
       DEPRECATED_FEATURE_TEST(DeprecatedFlushAccessLogOnNewRequest)) {
  std::string base_yaml_string = R"EOF(
      codec_type: http1
      stat_prefix: my_stat_prefix
      route_config:
        virtual_hosts:
        - name: default
          domains:
          - "*"
          routes:
          - match:
              prefix: "/"
            route:
              cluster: fake_cluster
      http_filters:
      - name: envoy.filters.http.router
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
    )EOF";

  {
    std::string yaml_string = base_yaml_string + R"EOF(
      flush_access_log_on_new_request: true # deprecated field
    )EOF";

    HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                       date_provider_, route_config_provider_manager_,
                                       &scoped_routes_config_provider_manager_, tracer_manager_,
                                       *filter_config_provider_manager_, creation_status_);
    ASSERT_OK(creation_status_);

    EXPECT_TRUE(config.flushAccessLogOnNewRequest());
  }

  {
    std::string yaml_string = base_yaml_string + R"EOF(
      access_log_options:
        flush_access_log_on_new_request: true
      flush_access_log_on_new_request: true # deprecated field
    )EOF";

    EXPECT_THROW_WITH_MESSAGE(
        createHttpConnectionManagerConfig(yaml_string), EnvoyException,
        "Only one of flush_access_log_on_new_request or access_log_options can be specified.");
  }

  {
    std::string yaml_string = base_yaml_string + R"EOF(
      access_log_options:
        flush_access_log_on_new_request: true
      access_log_flush_interval: 1s # deprecated field
    )EOF";

    EXPECT_THROW_WITH_MESSAGE(
        createHttpConnectionManagerConfig(yaml_string), EnvoyException,
        "Only one of access_log_flush_interval or access_log_options can be specified.");
  }
}

TEST_F(HttpConnectionManagerConfigTest, AccessLogFlushInterval) {
  std::string base_yaml_string = R"EOF(
      codec_type: http1
      stat_prefix: my_stat_prefix
      route_config:
        virtual_hosts:
        - name: default
          domains:
          - "*"
          routes:
          - match:
              prefix: "/"
            route:
              cluster: fake_cluster
      http_filters:
      - name: envoy.filters.http.router
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
    )EOF";

  {
    HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(base_yaml_string),
                                       context_, date_provider_, route_config_provider_manager_,
                                       &scoped_routes_config_provider_manager_, tracer_manager_,
                                       *filter_config_provider_manager_, creation_status_);
    ASSERT_OK(creation_status_);

    EXPECT_FALSE(config.accessLogFlushInterval().has_value());
  }

  {
    std::string yaml_string = base_yaml_string + R"EOF(
      access_log_options:
        access_log_flush_interval: 1s
    )EOF";

    HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                       date_provider_, route_config_provider_manager_,
                                       &scoped_routes_config_provider_manager_, tracer_manager_,
                                       *filter_config_provider_manager_, creation_status_);
    ASSERT_OK(creation_status_);

    EXPECT_TRUE(config.accessLogFlushInterval().has_value());
    EXPECT_EQ(std::chrono::seconds(1), config.accessLogFlushInterval().value());
  }
}

TEST_F(HttpConnectionManagerConfigTest, DEPRECATED_FEATURE_TEST(DeprecatedAccessLogFlushInterval)) {
  std::string base_yaml_string = R"EOF(
      codec_type: http1
      stat_prefix: my_stat_prefix
      route_config:
        virtual_hosts:
        - name: default
          domains:
          - "*"
          routes:
          - match:
              prefix: "/"
            route:
              cluster: fake_cluster
      http_filters:
      - name: envoy.filters.http.router
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
    )EOF";

  {
    std::string yaml_string = base_yaml_string + R"EOF(
      access_log_flush_interval: 1s # deprecated field
    )EOF";

    HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                       date_provider_, route_config_provider_manager_,
                                       &scoped_routes_config_provider_manager_, tracer_manager_,
                                       *filter_config_provider_manager_, creation_status_);
    ASSERT_OK(creation_status_);

    EXPECT_TRUE(config.accessLogFlushInterval().has_value());
    EXPECT_EQ(std::chrono::seconds(1), config.accessLogFlushInterval().value());
  }

  {
    std::string yaml_string = base_yaml_string + R"EOF(
      access_log_options:
        access_log_flush_interval: 1s
      access_log_flush_interval: 1s # deprecated field
    )EOF";

    EXPECT_THROW_WITH_MESSAGE(
        createHttpConnectionManagerConfig(yaml_string), EnvoyException,
        "Only one of access_log_flush_interval or access_log_options can be specified.");
  }

  {
    std::string yaml_string = base_yaml_string + R"EOF(
      access_log_options:
        access_log_flush_interval: 1s
      flush_access_log_on_new_request: true # deprecated field
    )EOF";

    EXPECT_THROW_WITH_MESSAGE(
        createHttpConnectionManagerConfig(yaml_string), EnvoyException,
        "Only one of flush_access_log_on_new_request or access_log_options can be specified.");
  }
}

TEST_F(HttpConnectionManagerConfigTest, BadAccessLogConfig) {
  std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: my_stat_prefix
route_config:
  virtual_hosts:
  - name: default
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: fake_cluster
http_filters:
- name: encoder-decoder-buffer-filter
  config: {}
access_log:
- name: accesslog
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.access_loggers.file.v3.FileAccessLog
    path: "/dev/null"
  filter: []
  )EOF";

  EXPECT_THROW(parseHttpConnectionManagerFromYaml(yaml_string), EnvoyException);
}

TEST_F(HttpConnectionManagerConfigTest, BadAccessLogType) {
  std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: my_stat_prefix
route_config:
  virtual_hosts:
  - name: default
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: fake_cluster
http_filters:
- name: encoder-decoder-buffer-filter
access_log:
- name: accesslog
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.access_loggers.file.v3.FileAccessLog
    path: "/dev/null"
  filter:
    bad_type: {}
  )EOF";

  EXPECT_THROW(parseHttpConnectionManagerFromYaml(yaml_string), EnvoyException);
}

TEST_F(HttpConnectionManagerConfigTest, BadAccessLogNestedTypes) {
  std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: my_stat_prefix
route_config:
  virtual_hosts:
  - name: default
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: fake_cluster
http_filters:
- name: encoder-decoder-buffer-filter
access_log:
- name: accesslog
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.access_loggers.file.v3.FileAccessLog
    path: "/dev/null"
  filter:
    and_filter:
      filters:
      - or_filter:
          filters:
          - duration_filter:
              op: ">="
              value: 10000
          - bad_type: {}
      - not_health_check_filter: {}
  )EOF";

  EXPECT_THROW(parseHttpConnectionManagerFromYaml(yaml_string), EnvoyException);
}

// Validates that HttpConnectionManagerConfig construction succeeds when there are no collisions
// between named and user defined parameters, and server push is not modified.
TEST_F(HttpConnectionManagerConfigTest, UserDefinedSettingsNoCollision) {
  const std::string yaml_string = R"EOF(
codec_type: http2
stat_prefix: my_stat_prefix
route_config:
  virtual_hosts:
  - name: default
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: fake_cluster
http_filters:
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
http2_protocol_options:
  hpack_table_size: 1024
  custom_settings_parameters: { identifier: 3, value: 2048 }
  )EOF";
  // This will throw when Http2ProtocolOptions validation fails.
  createHttpConnectionManagerConfig(yaml_string);
}

// Validates that named and user defined parameter collisions will trigger a config validation
// failure.
TEST_F(HttpConnectionManagerConfigTest, UserDefinedSettingsNamedParameterCollision) {
  // Override both hpack_table_size (id = 0x1) and max_concurrent_streams (id = 0x3) with custom
  // parameters of the same and different values (respectively).
  const std::string yaml_string = R"EOF(
codec_type: http2
stat_prefix: my_stat_prefix
route_config:
  virtual_hosts:
  - name: default
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: fake_cluster
http_filters:
- name: encoder-decoder-buffer-filter
http2_protocol_options:
  hpack_table_size: 2048
  max_concurrent_streams: 4096
  custom_settings_parameters:
    - { identifier: 1, value: 2048 }
    - { identifier: 3, value: 1024 }
  )EOF";
  EXPECT_THROW_WITH_REGEX(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      R"(the \{hpack_table_size,max_concurrent_streams\} HTTP/2 SETTINGS parameter\(s\) can not be)"
      " configured");
}

// Validates that `allow_connect` can only be configured through the named field. All other
// SETTINGS parameters can be set via the named _or_ custom parameters fields, but `allow_connect`
// required an exception due to the use of a primitive type which does not support presence
// checks.
TEST_F(HttpConnectionManagerConfigTest, UserDefinedSettingsAllowConnectOnlyViaNamedField) {
  const std::string yaml_string = R"EOF(
codec_type: http2
stat_prefix: my_stat_prefix
route_config:
  virtual_hosts:
  - name: default
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: fake_cluster
http_filters:
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
http2_protocol_options:
  custom_settings_parameters:
    - { identifier: 8, value: 0 }
  )EOF";
  EXPECT_THROW_WITH_REGEX(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "the \"allow_connect\" SETTINGS parameter must only be configured through the named field");

  const std::string yaml_string2 = R"EOF(
codec_type: http2
stat_prefix: my_stat_prefix
route_config:
  virtual_hosts:
  - name: default
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: fake_cluster
http_filters:
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
http2_protocol_options:
  allow_connect: true
  )EOF";
  createHttpConnectionManagerConfig(yaml_string2);
}

// Validates that setting the server push parameter via user defined parameters is disallowed.
TEST_F(HttpConnectionManagerConfigTest, UserDefinedSettingsDisallowServerPush) {
  const std::string yaml_string = R"EOF(
codec_type: http2
stat_prefix: my_stat_prefix
route_config:
  virtual_hosts:
  - name: default
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: fake_cluster
http_filters:
- name: encoder-decoder-buffer-filter
http2_protocol_options:
  custom_settings_parameters: { identifier: 2, value: 1 }
  )EOF";

  EXPECT_THROW_WITH_REGEX(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "server push is not supported by Envoy and can not be enabled via a SETTINGS parameter.");

  // Specify both the server push parameter and colliding named and user defined parameters.
  const std::string yaml_string2 = R"EOF(
codec_type: http2
stat_prefix: my_stat_prefix
route_config:
  virtual_hosts:
  - name: default
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: fake_cluster
http_filters:
- name: encoder-decoder-buffer-filter
http2_protocol_options:
  hpack_table_size: 2048
  max_concurrent_streams: 4096
  custom_settings_parameters:
    - { identifier: 1, value: 2048 }
    - { identifier: 2, value: 1 }
    - { identifier: 3, value: 1024 }
  )EOF";

  // The server push exception is thrown first.
  EXPECT_THROW_WITH_REGEX(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "server push is not supported by Envoy and can not be enabled via a SETTINGS parameter.");
}

// Validates that inconsistent custom parameters are rejected.
TEST_F(HttpConnectionManagerConfigTest, UserDefinedSettingsRejectInconsistentCustomParameters) {
  const std::string yaml_string = R"EOF(
codec_type: http2
stat_prefix: my_stat_prefix
route_config:
  virtual_hosts:
  - name: default
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: fake_cluster
http_filters:
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
http2_protocol_options:
  custom_settings_parameters:
    - { identifier: 10, value: 0 }
    - { identifier: 10, value: 1 }
    - { identifier: 12, value: 10 }
    - { identifier: 14, value: 1 }
    - { identifier: 12, value: 10 }
  )EOF";
  EXPECT_THROW_WITH_REGEX(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      R"(inconsistent HTTP/2 custom SETTINGS parameter\(s\) detected; identifiers = \{0x0a\})");
}

TEST_F(HttpConnectionManagerConfigTest, AlwaysSetRequestIdInResponseDefault) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_FALSE(config.alwaysSetRequestIdInResponse());
}

TEST_F(HttpConnectionManagerConfigTest, AlwaysSetRequestIdInResponseConfigured) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  always_set_request_id_in_response: true
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_TRUE(config.alwaysSetRequestIdInResponse());
}

namespace {

class TestRequestIDExtension : public Http::RequestIDExtension {
public:
  TestRequestIDExtension(const test::http_connection_manager::CustomRequestIDExtension& config)
      : config_(config) {}

  void set(Http::RequestHeaderMap&, bool, bool) override {}
  void setInResponse(Http::ResponseHeaderMap&, const Http::RequestHeaderMap&) override {}
  std::optional<absl::string_view> get(const Http::RequestHeaderMap&) const override {
    return std::nullopt;
  }
  std::optional<uint64_t> getInteger(const Http::RequestHeaderMap&) const override {
    return std::nullopt;
  }
  Tracing::Reason getTraceReason(const Http::RequestHeaderMap&) override {
    return Tracing::Reason::Sampling;
  }
  void setTraceReason(Http::RequestHeaderMap&, Tracing::Reason) override {}
  bool useRequestIdForTraceSampling() const override { return true; }
  std::string testField() { return config_.test_field(); }

private:
  test::http_connection_manager::CustomRequestIDExtension config_;
};

class TestRequestIDExtensionFactory : public Server::Configuration::RequestIDExtensionFactory {
public:
  std::string name() const override {
    return "test.http_connection_manager.CustomRequestIDExtension";
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<test::http_connection_manager::CustomRequestIDExtension>();
  }

  Http::RequestIDExtensionSharedPtr
  createExtensionInstance(const Protobuf::Message& config,
                          Server::Configuration::FactoryContext& context) override {
    const auto& custom_config = MessageUtil::downcastAndValidate<
        const test::http_connection_manager::CustomRequestIDExtension&>(
        config, context.messageValidationVisitor());
    return std::make_shared<TestRequestIDExtension>(custom_config);
  }
};

} // namespace

TEST_F(HttpConnectionManagerConfigTest, CustomRequestIDExtension) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  request_id_extension:
    typed_config:
      "@type": type.googleapis.com/test.http_connection_manager.CustomRequestIDExtension
      test_field: example
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  TestRequestIDExtensionFactory factory;
  Registry::InjectFactory<Server::Configuration::RequestIDExtensionFactory> registration(factory);

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  auto request_id_extension =
      dynamic_cast<TestRequestIDExtension*>(config.requestIDExtension().get());
  ASSERT_NE(nullptr, request_id_extension);
  EXPECT_EQ("example", request_id_extension->testField());
}

TEST_F(HttpConnectionManagerConfigTest, UnknownRequestIDExtension) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  request_id_extension:
    typed_config:
      "@type": type.googleapis.com/test.http_connection_manager.UnknownRequestIDExtension
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_THROW_WITH_REGEX(createHttpConnectionManagerConfig(yaml_string), EnvoyException,
                          "Didn't find a registered implementation for type");
}

TEST_F(HttpConnectionManagerConfigTest, UnknownHttpFilterWithException) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.unknown
  )EOF";

  EXPECT_THROW_WITH_REGEX(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "Didn't find a registered implementation for 'envoy.filters.http.unknown' with type URL: ''");
}

TEST_F(HttpConnectionManagerConfigTest, UnknownOptionalHttpFilterWithIgnore) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.unknown
    is_optional: true
  )EOF";

  createHttpConnectionManagerConfig(yaml_string);
}

TEST_F(HttpConnectionManagerConfigTest, DefaultRequestIDExtension) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  auto request_id_extension = dynamic_cast<Extensions::RequestId::UUIDRequestIDExtension*>(
      config.requestIDExtension().get());
  ASSERT_NE(nullptr, request_id_extension);
  EXPECT_TRUE(request_id_extension->packTraceReason());
  EXPECT_EQ(request_id_extension->useRequestIdForTraceSampling(), true);
}

TEST_F(HttpConnectionManagerConfigTest, DefaultRequestIDExtensionWithParams) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  request_id_extension:
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.request_id.uuid.v3.UuidRequestIdConfig
      pack_trace_reason: false
      use_request_id_for_trace_sampling: false
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  auto request_id_extension = dynamic_cast<Extensions::RequestId::UUIDRequestIDExtension*>(
      config.requestIDExtension().get());
  ASSERT_NE(nullptr, request_id_extension);
  EXPECT_FALSE(request_id_extension->packTraceReason());
  EXPECT_EQ(request_id_extension->useRequestIdForTraceSampling(), false);
}

TEST_F(HttpConnectionManagerConfigTest, UnknownOriginalIPDetectionExtension) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  original_ip_detection_extensions:
  - name: envoy.http.original_ip_detection.UnknownOriginalIPDetectionExtension
    typed_config:
      "@type": type.googleapis.com/google.protobuf.StringValue
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_THROW_WITH_REGEX(createHttpConnectionManagerConfig(yaml_string), EnvoyException,
                          "Original IP detection extension not found: "
                          "'envoy.http.original_ip_detection.UnknownOriginalIPDetectionExtension'");
}

TEST_F(HttpConnectionManagerConfigTest, UnknownEarlyHeaderMutationExtension) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  early_header_mutation_extensions:
  - name: envoy.http.early_header_mutation.UnknownEarlyHeaderMutationExtension
    typed_config:
      "@type": type.googleapis.com/google.protobuf.StringValue
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_THROW_WITH_REGEX(createHttpConnectionManagerConfig(yaml_string), EnvoyException,
                          "Early header mutation extension not found: "
                          "'envoy.http.early_header_mutation.UnknownEarlyHeaderMutationExtension'");
}

namespace {

class OriginalIPDetectionExtensionNotCreatedFactory : public Http::OriginalIPDetectionFactory {
public:
  absl::StatusOr<Http::OriginalIPDetectionSharedPtr>
  createExtension(const Protobuf::Message&, Server::Configuration::FactoryContext&) override {
    return nullptr;
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::UInt32Value>();
  }

  std::string name() const override {
    return "envoy.http.original_ip_detection.OriginalIPDetectionExtensionNotCreated";
  }
};

class EarlyHeaderMutationExtensionNotCreatedFactory : public Http::EarlyHeaderMutationFactory {
public:
  Http::EarlyHeaderMutationPtr createExtension(const Protobuf::Message&,
                                               Server::Configuration::FactoryContext&) override {
    return nullptr;
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::UInt32Value>();
  }

  std::string name() const override {
    return "envoy.http.early_header_mutation.EarlyHeaderMutationExtensionNotCreated";
  }
};

} // namespace

TEST_F(HttpConnectionManagerConfigTest, OriginalIPDetectionExtensionNotCreated) {
  OriginalIPDetectionExtensionNotCreatedFactory factory;
  Registry::InjectFactory<Http::OriginalIPDetectionFactory> registration(factory);

  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  original_ip_detection_extensions:
  - name: envoy.http.original_ip_detection.OriginalIPDetectionExtensionNotCreated
    typed_config:
      "@type": type.googleapis.com/google.protobuf.UInt32Value
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_THROW_WITH_REGEX(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "Original IP detection extension could not be created: "
      "'envoy.http.original_ip_detection.OriginalIPDetectionExtensionNotCreated'");
}

TEST_F(HttpConnectionManagerConfigTest, EarlyHeaderMutationExtensionNotCreated) {
  EarlyHeaderMutationExtensionNotCreatedFactory factory;
  Registry::InjectFactory<Http::EarlyHeaderMutationFactory> registration(factory);

  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  early_header_mutation_extensions:
  - name: envoy.http.early_header_mutation.EarlyHeaderMutationExtensionNotCreated
    typed_config:
      "@type": type.googleapis.com/google.protobuf.UInt32Value
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_THROW_WITH_REGEX(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "Early header mutation extension could not be created: "
      "'envoy.http.early_header_mutation.EarlyHeaderMutationExtensionNotCreated'");
}

TEST_F(HttpConnectionManagerConfigTest, OriginalIPDetectionExtension) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  original_ip_detection_extensions:
  - name: envoy.http.original_ip_detection.custom_header
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.http.original_ip_detection.custom_header.v3.CustomHeaderConfig
      header_name: x-ip-header
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  const auto& original_ip_detection_extensions = config.originalIpDetectionExtensions();
  EXPECT_EQ(1, original_ip_detection_extensions.size());
}

TEST_F(HttpConnectionManagerConfigTest, EarlyHeaderMutationExtension) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  early_header_mutation_extensions:
  - name: envoy.http.early_header_mutation.header_mutation
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.http.early_header_mutation.header_mutation.v3.HeaderMutation
      mutations:
      - remove: "flag-header"
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  const auto& early_header_mutation_extensions = config.earlyHeaderMutationExtensions();
  EXPECT_EQ(1, early_header_mutation_extensions.size());
}

TEST_F(HttpConnectionManagerConfigTest, OriginalIPDetectionExtensionMixedWithUseRemoteAddress) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  use_remote_address: true
  original_ip_detection_extensions:
  - name: envoy.http.original_ip_detection.custom_header
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.http.original_ip_detection.custom_header.v3.CustomHeaderConfig
      header_name: x-ip-header
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_THROW_WITH_REGEX(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "Original IP detection extensions and use_remote_address may not be mixed");
}

TEST_F(HttpConnectionManagerConfigTest, OriginalIPDetectionExtensionMixedWithNumTrustedHops) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  xff_num_trusted_hops: 1
  original_ip_detection_extensions:
  - name: envoy.http.original_ip_detection.custom_header
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.http.original_ip_detection.custom_header.v3.CustomHeaderConfig
      header_name: x-ip-header
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_THROW_WITH_REGEX(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "Original IP detection extensions and xff_num_trusted_hops may not be mixed");
}

TEST_F(HttpConnectionManagerConfigTest, DynamicFilterWarmingNoDefault) {
  const std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: foo
  config_discovery:
    config_source: { ads: {} }
    apply_default_config_without_warming: true
    type_urls:
    - type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "Error: filter config foo applied without warming but has no default config.");
}

TEST_F(HttpConnectionManagerConfigTest, DynamicFilterBadDefault) {
  const std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: foo
  config_discovery:
    config_source: { ads: {} }
    default_config:
      "@type": type.googleapis.com/google.protobuf.Value
    type_urls:
    - type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "Error: cannot find filter factory foo for default filter configuration with type URL "
      "type.googleapis.com/google.protobuf.Value.");
}

TEST_F(HttpConnectionManagerConfigTest, DynamicFilterDefaultNotTerminal) {
  const std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: foo
  config_discovery:
    config_source: { ads: {} }
    default_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.health_check.v3.HealthCheck
      pass_through_mode: false
    type_urls:
    - type.googleapis.com/envoy.extensions.filters.http.health_check.v3.HealthCheck
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "Error: non-terminal filter named foo of type envoy.filters.http.health_check is the last "
      "filter in a http filter chain.");
}

TEST_F(HttpConnectionManagerConfigTest, DynamicFilterDefaultTerminal) {
  const std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: foo
  config_discovery:
    config_source: { ads: {} }
    default_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
    type_urls:
    - type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(createHttpConnectionManagerConfig(yaml_string), EnvoyException,
                            "Error: terminal filter named foo of type envoy.filters.http.router "
                            "must be the last filter in a http filter chain.");
}

TEST_F(HttpConnectionManagerConfigTest, DynamicFilterDefaultRequireTypeUrl) {
  const std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: foo
  config_discovery:
    config_source: { ads: {} }
    default_config:
      "@type": type.googleapis.com/xds.type.v3.TypedStruct
      type_url: type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
    type_urls:
    - type.googleapis.com/envoy.extensions.filters.http.health_check.v3.HealthCheck
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "Error: filter config has type URL envoy.extensions.filters.http.router.v3.Router but "
      "expect envoy.extensions.filters.http.health_check.v3.HealthCheck.");
}

TEST_F(HttpConnectionManagerConfigTest, DynamicFilterDefaultRequireTypeUrlWithOldTypedStruct) {
  const std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: foo
  config_discovery:
    config_source: { ads: {} }
    default_config:
      "@type": type.googleapis.com/udpa.type.v1.TypedStruct
      type_url: type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
    type_urls:
    - type.googleapis.com/envoy.extensions.filters.http.health_check.v3.HealthCheck
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "Error: filter config has type URL envoy.extensions.filters.http.router.v3.Router but "
      "expect envoy.extensions.filters.http.health_check.v3.HealthCheck.");
}

TEST_F(HttpConnectionManagerConfigTest, DynamicFilterRequireTypeUrlMissingFactory) {
  const std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: foo
  config_discovery:
    config_source: { ads: {} }
    type_urls:
    - type.googleapis.com/google.protobuf.Value
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "Error: no factory found for a required type URL google.protobuf.Value.");
}

TEST_F(HttpConnectionManagerConfigTest, DynamicFilterDefaultValid) {
  const std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: foo
  config_discovery:
    config_source: { ads: {} }
    default_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.health_check.v3.HealthCheck
      pass_through_mode: false
    type_urls:
    - type.googleapis.com/envoy.extensions.filters.http.health_check.v3.HealthCheck
    apply_default_config_without_warming: true
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  createHttpConnectionManagerConfig(yaml_string);
}

TEST_F(HttpConnectionManagerConfigTest, PathWithEscapedSlashesActionDefault) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<const envoy::type::v3::FractionalPercent&>()))
      .WillRepeatedly(Return(true));
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_, getInteger(_, _))
      .Times(AnyNumber());
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              getInteger("http_connection_manager.path_with_escaped_slashes_action", 0))
      .WillRepeatedly(Return(0));
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(envoy::extensions::filters::network::http_connection_manager::v3::
                HttpConnectionManager::KEEP_UNCHANGED,
            config.pathWithEscapedSlashesAction());
}

TEST_F(HttpConnectionManagerConfigTest, PathWithEscapedSlashesActionDefaultOverriden) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  path_with_escaped_slashes_action: IMPLEMENTATION_SPECIFIC_DEFAULT
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<const envoy::type::v3::FractionalPercent&>()))
      .WillRepeatedly(Return(true));
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_, getInteger(_, _))
      .Times(AnyNumber());
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              getInteger("http_connection_manager.path_with_escaped_slashes_action", 0))
      .WillRepeatedly(Return(3));
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(envoy::extensions::filters::network::http_connection_manager::v3::
                HttpConnectionManager::UNESCAPE_AND_REDIRECT,
            config.pathWithEscapedSlashesAction());

  // Check the UNESCAPE_AND_FORWARD override to mollify coverage check
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              getInteger("http_connection_manager.path_with_escaped_slashes_action", 0))
      .WillRepeatedly(Return(4));
  HttpConnectionManagerConfig config1(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                      date_provider_, route_config_provider_manager_,
                                      &scoped_routes_config_provider_manager_, tracer_manager_,
                                      *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(envoy::extensions::filters::network::http_connection_manager::v3::
                HttpConnectionManager::UNESCAPE_AND_FORWARD,
            config1.pathWithEscapedSlashesAction());
}

// Verify that runtime override does not affect non default configuration value.
TEST_F(HttpConnectionManagerConfigTest,
       PathWithEscapedSlashesActionRuntimeOverrideDoesNotChangeNonDefaultConfigValue) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  path_with_escaped_slashes_action: REJECT_REQUEST
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<const envoy::type::v3::FractionalPercent&>()))
      .WillRepeatedly(Return(true));
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_, getInteger(_, _))
      .Times(AnyNumber());
  // When configuration value is not the IMPLEMENTATION_SPECIFIC_DEFAULT the runtime override should
  // not even be considered.
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              getInteger("http_connection_manager.path_with_escaped_slashes_action", 0))
      .Times(0);
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(envoy::extensions::filters::network::http_connection_manager::v3::
                HttpConnectionManager::REJECT_REQUEST,
            config.pathWithEscapedSlashesAction());
}

// Verify that disabling unescaping slashes results in the KEEP_UNCHANGED action when config is
// value is not set.
TEST_F(HttpConnectionManagerConfigTest, PathWithEscapedSlashesActionDefaultOverridenAndDisabled) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<uint64_t>()))
      .WillRepeatedly(Invoke(&context_.server_factory_context_.runtime_loader_.snapshot_,
                             &Runtime::MockSnapshot::featureEnabledDefault));
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled("http_connection_manager.path_with_escaped_slashes_action_enabled",
                             An<const envoy::type::v3::FractionalPercent&>()))
      .WillRepeatedly(Return(false));
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_, getInteger(_, _))
      .Times(AnyNumber());
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              getInteger("http_connection_manager.path_with_escaped_slashes_action", 0))
      .Times(0);
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(envoy::extensions::filters::network::http_connection_manager::v3::
                HttpConnectionManager::KEEP_UNCHANGED,
            config.pathWithEscapedSlashesAction());
}

TEST_F(HttpConnectionManagerConfigTest, SetCurrentClientCertDetailsCertAndChain) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  forward_client_cert_details: APPEND_FORWARD
  set_current_client_cert_details:
    cert: true
    chain: true
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(Http::ForwardClientCertType::AppendForward, config.forwardClientCert());
  EXPECT_EQ(2, config.setCurrentClientCertDetails().size());
  EXPECT_EQ(Http::ClientCertDetailsType::Cert, config.setCurrentClientCertDetails()[0]);
  EXPECT_EQ(Http::ClientCertDetailsType::Chain, config.setCurrentClientCertDetails()[1]);
}

TEST_F(HttpConnectionManagerConfigTest, SetCurrentClientCertDetailsIssuer) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  forward_client_cert_details: APPEND_FORWARD
  set_current_client_cert_details:
    subject: true
    issuer: true
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_EQ(Http::ForwardClientCertType::AppendForward, config.forwardClientCert());
  EXPECT_EQ(2, config.setCurrentClientCertDetails().size());
  EXPECT_EQ(Http::ClientCertDetailsType::Subject, config.setCurrentClientCertDetails()[0]);
  EXPECT_EQ(Http::ClientCertDetailsType::Issuer, config.setCurrentClientCertDetails()[1]);
}

TEST_F(HttpConnectionManagerConfigTest, ForwardClientCertMatcher) {
  // Test that forward_client_cert_matcher is properly parsed and can match on request headers.
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  forward_client_cert_details: SANITIZE
  forward_client_cert_matcher:
    matcher_list:
      matchers:
      - predicate:
          single_predicate:
            input:
              name: envoy.matching.inputs.request_headers
              typed_config:
                "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
                header_name: ":path"
            value_match:
              prefix: "/mtls"
        on_match:
          action:
            name: forward_client_cert
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.ForwardClientCertConfig
              forward_client_cert_details: APPEND_FORWARD
              set_current_client_cert_details:
                cert: true
                subject: true
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  // Verify the default forward_client_cert is SANITIZE.
  EXPECT_EQ(Http::ForwardClientCertType::Sanitize, config.forwardClientCert());

  // Verify the matcher is created.
  EXPECT_NE(nullptr, config.forwardClientCertMatcher());
}

TEST_F(HttpConnectionManagerConfigTest, ForwardClientCertMatcherWithMultipleActions) {
  // Test matcher with multiple matchers/actions for different paths.
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  forward_client_cert_details: SANITIZE
  forward_client_cert_matcher:
    matcher_list:
      matchers:
      - predicate:
          single_predicate:
            input:
              name: envoy.matching.inputs.request_headers
              typed_config:
                "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
                header_name: ":path"
            value_match:
              prefix: "/internal"
        on_match:
          action:
            name: forward_client_cert
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.ForwardClientCertConfig
              forward_client_cert_details: FORWARD_ONLY
      - predicate:
          single_predicate:
            input:
              name: envoy.matching.inputs.request_headers
              typed_config:
                "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
                header_name: ":path"
            value_match:
              prefix: "/external"
        on_match:
          action:
            name: forward_client_cert
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.ForwardClientCertConfig
              forward_client_cert_details: SANITIZE_SET
              set_current_client_cert_details:
                cert: true
                chain: true
                dns: true
                uri: true
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  // Verify the matcher is created.
  EXPECT_NE(nullptr, config.forwardClientCertMatcher());
}

TEST_F(HttpConnectionManagerConfigTest, ForwardClientCertMatcherAllDetailsTypes) {
  // Test that all forward client cert detail types are properly handled.
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  forward_client_cert_details: SANITIZE
  forward_client_cert_matcher:
    on_no_match:
      action:
        name: forward_client_cert
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.ForwardClientCertConfig
          forward_client_cert_details: ALWAYS_FORWARD_ONLY
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  // Verify the matcher is created.
  EXPECT_NE(nullptr, config.forwardClientCertMatcher());
}

namespace {

class TestHeaderValidatorFactoryConfig : public Http::HeaderValidatorFactoryConfig {
public:
  std::string name() const override { return "test.http_connection_manager.CustomHeaderValidator"; }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<test::http_connection_manager::CustomHeaderValidator>();
  }

  Http::HeaderValidatorFactoryPtr
  createFromProto(const Protobuf::Message&, Server::Configuration::ServerFactoryContext&) override {
    auto header_validator = std::make_unique<StrictMock<Http::MockHeaderValidatorFactory>>();
    EXPECT_CALL(*header_validator, createServerHeaderValidator(Http::Protocol::Http2, _))
        .WillOnce([]() { return std::make_unique<StrictMock<Http::MockServerHeaderValidator>>(); });
    return header_validator;
  }
};

// Override the default config factory such that the test can validate the UHV config proto that
// HCM factory synthesized.
class DefaultHeaderValidatorFactoryConfigOverride : public Http::HeaderValidatorFactoryConfig {
public:
  DefaultHeaderValidatorFactoryConfigOverride(
      ::envoy::extensions::http::header_validators::envoy_default::v3::HeaderValidatorConfig&
          config)
      : config_(config) {}
  std::string name() const override { return "envoy.http.header_validators.envoy_default"; }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<
        ::envoy::extensions::http::header_validators::envoy_default::v3::HeaderValidatorConfig>();
  }

  Http::HeaderValidatorFactoryPtr
  createFromProto(const Protobuf::Message& message,
                  Server::Configuration::ServerFactoryContext& server_context) override {
    auto mptr = ::Envoy::Config::Utility::translateAnyToFactoryConfig(
        Envoy::Protobuf::DynamicCastMessage<Protobuf::Any>(message),
        server_context.messageValidationVisitor(), *this);
    const auto& proto_config =
        MessageUtil::downcastAndValidate<const ::envoy::extensions::http::header_validators::
                                             envoy_default::v3::HeaderValidatorConfig&>(
            *mptr, server_context.messageValidationVisitor());

    config_ = proto_config;
    auto header_validator = std::make_unique<StrictMock<Http::MockHeaderValidatorFactory>>();
    EXPECT_CALL(*header_validator, createServerHeaderValidator(Http::Protocol::Http2, _))
        .WillOnce([]() { return std::make_unique<StrictMock<Http::MockServerHeaderValidator>>(); });
    return header_validator;
  }

private:
  ::envoy::extensions::http::header_validators::envoy_default::v3::HeaderValidatorConfig& config_;
};

} // namespace

// Verify plumbing of the header validator factory.
TEST_F(HttpConnectionManagerConfigTest, HeaderValidatorConfig) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  typed_header_validation_config:
    name: custom_header_validator
    typed_config:
      "@type": type.googleapis.com/test.http_connection_manager.CustomHeaderValidator
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  // Enable UHV runtime flag to test config translation
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_universal_header_validator", "true"}});

  TestHeaderValidatorFactoryConfig factory;
  Registry::InjectFactory<Http::HeaderValidatorFactoryConfig> registration(factory);
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<uint64_t>()))
      .WillRepeatedly(Invoke(&context_.server_factory_context_.runtime_loader_.snapshot_,
                             &Runtime::MockSnapshot::featureEnabledDefault));
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_, getInteger(_, _))
      .Times(AnyNumber());
#ifdef ENVOY_ENABLE_UHV
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_NE(nullptr, config.makeHeaderValidator(Http::Protocol::Http2));
#else
  // If UHV is disabled, providing config should result in rejection
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
#endif
}

TEST_F(HttpConnectionManagerConfigTest, HeaderValidatorConfigWithRuntimeDisabled) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  typed_header_validation_config:
    name: custom_header_validator
    typed_config:
      "@type": type.googleapis.com/test.http_connection_manager.CustomHeaderValidator
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  TestHeaderValidatorFactoryConfig factory;
  Registry::InjectFactory<Http::HeaderValidatorFactoryConfig> registration(factory);
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<uint64_t>()))
      .WillRepeatedly(Invoke(&context_.server_factory_context_.runtime_loader_.snapshot_,
                             &Runtime::MockSnapshot::featureEnabledDefault));
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_, getInteger(_, _))
      .Times(AnyNumber());
#ifdef ENVOY_ENABLE_UHV
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  // Without envoy.reloadable_features.enable_universal_header_validator runtime set, UHV is always
  // disabled
  EXPECT_EQ(nullptr, config.makeHeaderValidator(Http::Protocol::Http2));
#else
  // If UHV is disabled, providing config should result in rejection
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_THAT(creation_status_, Not(IsOk()));
#endif
}

TEST_F(HttpConnectionManagerConfigTest, DefaultHeaderValidatorConfigWithRuntimeEnabled) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  // Enable UHV runtime flag to test config translation
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_universal_header_validator", "true"}});
  ::envoy::extensions::http::header_validators::envoy_default::v3::HeaderValidatorConfig
      proto_config;
  DefaultHeaderValidatorFactoryConfigOverride factory(proto_config);
  Registry::InjectFactory<Http::HeaderValidatorFactoryConfig> registration(factory);
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<uint64_t>()))
      .WillRepeatedly(Invoke(&context_.server_factory_context_.runtime_loader_.snapshot_,
                             &Runtime::MockSnapshot::featureEnabledDefault));
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_, getInteger(_, _))
      .Times(AnyNumber());
#ifdef ENVOY_ENABLE_UHV
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_NE(nullptr, config.makeHeaderValidator(Http::Protocol::Http2));
  EXPECT_FALSE(proto_config.restrict_http_methods());
  EXPECT_FALSE(proto_config.strip_fragment_from_path());
  EXPECT_TRUE(proto_config.uri_path_normalization_options().skip_path_normalization());
  EXPECT_TRUE(proto_config.uri_path_normalization_options().skip_merging_slashes());
  EXPECT_EQ(proto_config.uri_path_normalization_options().path_with_escaped_slashes_action(),
            ::envoy::extensions::http::header_validators::envoy_default::v3::HeaderValidatorConfig::
                UriPathNormalizationOptions::KEEP_UNCHANGED);
  EXPECT_FALSE(proto_config.http1_protocol_options().allow_chunked_length());
#else
  // If UHV is disabled, enabling envoy.reloadable_features.enable_universal_header_validator should
  // result in rejection
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_THAT(creation_status_, Not(IsOk()));
#endif
}

TEST_F(HttpConnectionManagerConfigTest, DefaultHeaderValidatorConfig) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  ::envoy::extensions::http::header_validators::envoy_default::v3::HeaderValidatorConfig
      proto_config;
  DefaultHeaderValidatorFactoryConfigOverride factory(proto_config);
  Registry::InjectFactory<Http::HeaderValidatorFactoryConfig> registration(factory);
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<uint64_t>()))
      .WillRepeatedly(Invoke(&context_.server_factory_context_.runtime_loader_.snapshot_,
                             &Runtime::MockSnapshot::featureEnabledDefault));
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_, getInteger(_, _))
      .Times(AnyNumber());
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);

  // Without envoy.reloadable_features.enable_universal_header_validator runtime set, UHV is always
  // disabled
  EXPECT_EQ(nullptr, config.makeHeaderValidator(Http::Protocol::Http2));
}

TEST_F(HttpConnectionManagerConfigTest, TranslateLegacyConfigToDefaultHeaderValidatorConfig) {
  const std::string yaml_string = R"EOF(
  stat_prefix: ingress_http
  normalize_path: true
  merge_slashes: true
  path_with_escaped_slashes_action: UNESCAPE_AND_FORWARD
  http_protocol_options:
    allow_chunked_length: true
  route_config:
    name: local_route
  http_filters:
  - name: envoy.filters.http.router
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_universal_header_validator", "true"}});
  // Make sure the http_reject_path_with_fragment runtime value is reflected in config
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.http_reject_path_with_fragment", "false"}});

  ::envoy::extensions::http::header_validators::envoy_default::v3::HeaderValidatorConfig
      proto_config;
  DefaultHeaderValidatorFactoryConfigOverride factory(proto_config);
  Registry::InjectFactory<Http::HeaderValidatorFactoryConfig> registration(factory);
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_,
              featureEnabled(_, An<const envoy::type::v3::FractionalPercent&>()))
      .WillRepeatedly(Return(true));
  EXPECT_CALL(context_.server_factory_context_.runtime_loader_.snapshot_, getInteger(_, _))
      .Times(AnyNumber());
#ifdef ENVOY_ENABLE_UHV
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
  EXPECT_NE(nullptr, config.makeHeaderValidator(Http::Protocol::Http2));
  EXPECT_TRUE(proto_config.strip_fragment_from_path());
  EXPECT_FALSE(proto_config.restrict_http_methods());
  EXPECT_FALSE(proto_config.uri_path_normalization_options().skip_path_normalization());
  EXPECT_FALSE(proto_config.uri_path_normalization_options().skip_merging_slashes());
  EXPECT_EQ(proto_config.uri_path_normalization_options().path_with_escaped_slashes_action(),
            ::envoy::extensions::http::header_validators::envoy_default::v3::HeaderValidatorConfig::
                UriPathNormalizationOptions::UNESCAPE_AND_FORWARD);
  EXPECT_TRUE(proto_config.http1_protocol_options().allow_chunked_length());
#else
  // If UHV is disabled, enabling envoy.reloadable_features.enable_universal_header_validator should
  // result in rejection
  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  EXPECT_THAT(creation_status_, Not(IsOk()));
#endif
}

TEST_F(HttpConnectionManagerConfigTest, HealtchCheckIncorrectConfigTest) {
  const std::string yaml_string = R"EOF(
codec_type: http1
server_name: foo
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
http_filters:
- name: health_check
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.health_check.v3.HealthCheck
    pass_through_mode: false
    cluster_min_healthy_percentages:
      test: {value: nan}
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(
      createHttpConnectionManagerConfig(yaml_string), EnvoyException,
      "cluster_min_healthy_percentages contains a NaN value for cluster: test");
}

class HcmUtilityTest : public testing::Test {
public:
  HcmUtilityTest() {
    // Although different Listeners will have separate FactoryContexts,
    // those contexts must share the same SingletonManager.
    ON_CALL(context_two_.server_factory_context_, singletonManager())
        .WillByDefault([this]() -> Singleton::Manager& {
          return *context_one_.server_factory_context_.singleton_manager_;
        });
  }
  NiceMock<Server::Configuration::MockFactoryContext> context_one_;
  NiceMock<Server::Configuration::MockFactoryContext> context_two_;
};

TEST_F(HcmUtilityTest, EnsureCreateSingletonsActuallyReturnsTheSameInstances) {
  // Simulate `HttpConnectionManagerFilterConfigFactory::createFilterFactoryFromProtoTyped()`
  // call for filter instance "one".
  auto singletons_one = Utility::createSingletons(context_one_);

  EXPECT_THAT(singletons_one.date_provider_.get(), NotNull());
  EXPECT_THAT(singletons_one.route_config_provider_manager_.get(), NotNull());
  EXPECT_THAT(singletons_one.tracer_manager_.get(), NotNull());

  // Simulate `HttpConnectionManagerFilterConfigFactory::createFilterFactoryFromProtoTyped()`
  // call for filter instance "two".
  auto singletons_two = Utility::createSingletons(context_two_);

  // Ensure that returned values are still the same, even though the context has changed.
  EXPECT_EQ(singletons_two.date_provider_, singletons_one.date_provider_);
  EXPECT_EQ(singletons_two.route_config_provider_manager_,
            singletons_one.route_config_provider_manager_);
  EXPECT_EQ(singletons_two.scoped_routes_config_provider_manager_,
            singletons_one.scoped_routes_config_provider_manager_);
  EXPECT_EQ(singletons_two.tracer_manager_, singletons_one.tracer_manager_);
}

class HttpConnectionManagerMobileConfigTest : public HttpConnectionManagerConfigTest,
                                              public Event::TestUsingSimulatedTime {};

TEST_F(HttpConnectionManagerMobileConfigTest, Mobile) {
  const std::string yaml_string = R"EOF(
  config:
    stat_prefix: ingress_http
    route_config:
      name: local_route
    http_filters:
    - name: envoy.filters.http.router
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  envoy::extensions::filters::network::http_connection_manager::v3::EnvoyMobileHttpConnectionManager
      config;
  TestUtility::loadFromYamlAndValidate(yaml_string, config);

  MobileHttpConnectionManagerFilterConfigFactory factory;
  Network::FilterFactoryCb create_hcm_cb =
      factory.createFilterFactoryFromProto(config, context_).value();

  NiceMock<Network::MockFilterManager> fm;
  NiceMock<Network::MockReadFilterCallbacks> cb;
  Network::ReadFilterSharedPtr hcm_filter;
  Http::ConnectionManagerImpl* hcm = nullptr;
  EXPECT_CALL(fm, addReadFilter(_)).WillOnce([&](Network::ReadFilterSharedPtr manager) -> void {
    hcm_filter = manager;
    hcm = dynamic_cast<Http::ConnectionManagerImpl*>(manager.get());
  });
  create_hcm_cb(fm);
  ASSERT(hcm != nullptr);
  hcm->initializeReadFilterCallbacks(cb);
  EXPECT_FALSE(hcm->clearHopByHopResponseHeaders());
}

// Test valid configuration for forward_proto_config.
TEST_F(HttpConnectionManagerConfigTest, ForwardProtoConfigValid) {
  const std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
forward_proto_config:
  https_destination_ports: [443, 8443]
  http_destination_ports: [80, 8080]
http_filters:
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  EXPECT_OK(creation_status_);

  const auto& https_ports = config.httpsDestinationPorts();
  EXPECT_THAT(https_ports, UnorderedElementsAre(443, 8443));

  const auto& http_ports = config.httpDestinationPorts();
  EXPECT_THAT(http_ports, UnorderedElementsAre(80, 8080));
}

// Test empty forward_proto_config is valid (feature disabled).
TEST_F(HttpConnectionManagerConfigTest, ForwardProtoConfigEmpty) {
  const std::string yaml_string = R"EOF(
codec_type: http1
stat_prefix: router
route_config:
  virtual_hosts:
  - name: service
    domains:
    - "*"
    routes:
    - match:
        prefix: "/"
      route:
        cluster: cluster
forward_proto_config: {}
http_filters:
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  EXPECT_OK(creation_status_);
  EXPECT_TRUE(config.httpsDestinationPorts().empty());
  EXPECT_TRUE(config.httpDestinationPorts().empty());
}

class MockSrdsFactory : public Router::SrdsFactory {
public:
  std::string name() const override { return "envoy.srds_factory.default"; }
  std::unique_ptr<Envoy::Config::ConfigProviderManager>
  createScopedRoutesConfigProviderManager(Server::Configuration::ServerFactoryContext&,
                                          Router::RouteConfigProviderManager&) override {
    return nullptr;
  }
  MOCK_METHOD(Envoy::Config::ConfigProviderPtr, createConfigProvider,
              (const envoy::extensions::filters::network::http_connection_manager::v3::
                   HttpConnectionManager& config,
               Server::Configuration::ServerFactoryContext& factory_context,
               Init::Manager& init_manager, const std::string& stat_prefix,
               Envoy::Config::ConfigProviderManager& scoped_routes_config_provider_manager));
  MOCK_METHOD(Router::ScopeKeyBuilderPtr, createScopeKeyBuilder,
              (const envoy::extensions::filters::network::http_connection_manager::v3::
                   HttpConnectionManager& config));
};

// Test that SRDS createConfigProvider and createScopeKeyBuilder receive the listener init manager.
TEST_F(HttpConnectionManagerConfigTest, SrdsUsesListenerInitManager) {
  MockSrdsFactory mock_srds_factory;
  Registry::InjectFactory<Router::SrdsFactory> registration(mock_srds_factory);

  const std::string yaml_string = R"EOF(
stat_prefix: router
scoped_routes:
  name: scoped_routes
  scope_key_builder:
    fragments:
    - header_value_extractor:
        name: X-Route-Selector
        element_separator: ","
        element:
          separator: =
          key: vip
  rds_config_source:
    ads: {}
  scoped_rds:
    scoped_rds_config_source:
      ads: {}
http_filters:
- name: envoy.filters.http.router
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  )EOF";

  EXPECT_CALL(mock_srds_factory, createConfigProvider(_, _, Ref(context_.init_manager_), _, _))
      .WillOnce(Return(ByMove(Envoy::Config::ConfigProviderPtr())));
  EXPECT_CALL(mock_srds_factory, createScopeKeyBuilder(_))
      .WillOnce(Return(ByMove(Router::ScopeKeyBuilderPtr())));

  HttpConnectionManagerConfig config(parseHttpConnectionManagerFromYaml(yaml_string), context_,
                                     date_provider_, route_config_provider_manager_,
                                     &scoped_routes_config_provider_manager_, tracer_manager_,
                                     *filter_config_provider_manager_, creation_status_);
  ASSERT_OK(creation_status_);
}

} // namespace
} // namespace HttpConnectionManager
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
