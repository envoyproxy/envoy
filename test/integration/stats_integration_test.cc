#include <memory>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/core/v3/address.pb.h"
#include "envoy/config/metrics/v3/metrics_service.pb.h"
#include "envoy/extensions/filters/http/router/v3/router.pb.h"
#include "envoy/extensions/filters/http/upstream_codec/v3/upstream_codec.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/extensions/filters/network/tcp_proxy/v3/tcp_proxy.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/cert.pb.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats.h"

#include "source/common/config/well_known_names.h"
#include "source/common/memory/stats.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/stats/thread_local_store.h"

#include "test/common/memory/memory_test_utility.h"
#include "test/config/integration/certs/clientcert_hash.h"
#include "test/config/integration/certs/expired_cert_info.h"
#include "test/config/integration/certs/servercert_info.h"
#include "test/config/utility.h"
#include "test/integration/filters/test_filters.pb.h"
#include "test/integration/http_integration.h"
#include "test/integration/integration.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace {

class StatsIntegrationTest : public testing::TestWithParam<Network::Address::IpVersion>,
                             public BaseIntegrationTest {
public:
  StatsIntegrationTest() : BaseIntegrationTest(GetParam()) {}

  void initialize() override { BaseIntegrationTest::initialize(); }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, StatsIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(StatsIntegrationTest, WithDefaultConfig) {
  initialize();

  auto live = test_server_->gauge("server.live");
  EXPECT_EQ(live->value(), 1);
  EXPECT_EQ(live->tags().size(), 0);

  auto counter = test_server_->counter("http.config_test.rq_total");
  EXPECT_EQ(counter->tags().size(), 1);
  EXPECT_EQ(counter->tags()[0].name_, "envoy.http_conn_manager_prefix");
  EXPECT_EQ(counter->tags()[0].value_, "config_test");
}

TEST_P(StatsIntegrationTest, WithoutDefaultTagExtractors) {
  skip_tag_extraction_rule_check_ = true;
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    bootstrap.mutable_stats_config()->mutable_use_all_default_tags()->set_value(false);
  });
  initialize();

  auto counter = test_server_->counter("http.config_test.rq_total");
  EXPECT_EQ(counter->tags().size(), 0);
}

// Regression test for https://github.com/envoyproxy/envoy/pull/21069 making
// sure that the default error_level limits are not applied before runtime is
// created. As described by the linked issue, this simply bypasses regex size checks.
TEST_P(StatsIntegrationTest, DEPRECATED_FEATURE_TEST(WithLargeGoogleRE2Regex)) {
  // This limit of 1000 will be ignored.
  config_helper_.addRuntimeOverride("re2.max_program_size.error_level", "1000");
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    auto pattern = bootstrap.mutable_stats_config()
                       ->mutable_stats_matcher()
                       ->mutable_inclusion_list()
                       ->add_patterns();
    pattern->mutable_safe_regex()->mutable_google_re2();
    pattern->mutable_safe_regex()->set_regex(
        "cluster.(metadata-cluster|iam-cluster|service-control-cluster|backend-cluster-sample-"
        "backend-s3fctubhaq-uc.a.run.app_443).upstream_rq_(reset|timeout|[1-5]xx)|listener.*");
  });
  use_lds_ = false;
  initialize();
}

TEST_P(StatsIntegrationTest, WithDefaultTagExtractors) {
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    bootstrap.mutable_stats_config()->mutable_use_all_default_tags()->set_value(true);
  });
  initialize();

  auto counter = test_server_->counter("http.config_test.rq_total");
  EXPECT_EQ(counter->tags().size(), 1);
  EXPECT_EQ(counter->tags()[0].name_, "envoy.http_conn_manager_prefix");
  EXPECT_EQ(counter->tags()[0].value_, "config_test");
}

// Given: a. use_all_default_tags = false, b. a tag specifier has the same name
// as a default tag extractor name but also has use defined regex.
// In this case we don't use default tag extractors (since use_all_default_tags
// is set to false explicitly) and just treat the tag specifier as a normal tag
// specifier having use defined regex.
TEST_P(StatsIntegrationTest, WithDefaultTagExtractorNameWithUserDefinedRegex) {
  std::string tag_name = Config::TagNames::get().HTTP_CONN_MANAGER_PREFIX;
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    bootstrap.mutable_stats_config()->mutable_use_all_default_tags()->set_value(false);
    auto tag_specifier = bootstrap.mutable_stats_config()->mutable_stats_tags()->Add();
    tag_specifier->set_tag_name(tag_name);
    tag_specifier->set_regex("((.*))");
  });
  initialize();

  auto counter = test_server_->counter("http.config_test.rq_total");
  EXPECT_EQ(counter->tags().size(), 1);
  EXPECT_EQ(counter->tags()[0].name_, tag_name);
  EXPECT_EQ(counter->tags()[0].value_, "http.config_test.rq_total");
}

TEST_P(StatsIntegrationTest, WithTagSpecifierMissingTagValue) {
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    bootstrap.mutable_stats_config()->mutable_use_all_default_tags()->set_value(false);
    auto tag_specifier = bootstrap.mutable_stats_config()->mutable_stats_tags()->Add();
    tag_specifier->set_tag_name("envoy.http_conn_manager_prefix");
  });
  initialize();

  auto counter = test_server_->counter("http.config_test.rq_total");
  EXPECT_EQ(counter->tags().size(), 1);
  EXPECT_EQ(counter->tags()[0].name_, "envoy.http_conn_manager_prefix");
  EXPECT_EQ(counter->tags()[0].value_, "config_test");
}

TEST_P(StatsIntegrationTest, WithTagSpecifierWithRegex) {
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    bootstrap.mutable_stats_config()->mutable_use_all_default_tags()->set_value(false);
    auto tag_specifier = bootstrap.mutable_stats_config()->mutable_stats_tags()->Add();
    tag_specifier->set_tag_name("my.http_conn_manager_prefix");
    tag_specifier->set_regex(R"(^(?:|listener(?=\.).*?\.)http\.((.*?)\.))");
  });
  initialize();

  auto counter = test_server_->counter("http.config_test.rq_total");
  EXPECT_EQ(counter->tags().size(), 1);
  EXPECT_EQ(counter->tags()[0].name_, "my.http_conn_manager_prefix");
  EXPECT_EQ(counter->tags()[0].value_, "config_test");
}

TEST_P(StatsIntegrationTest, WithTagSpecifierWithFixedValue) {
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    auto tag_specifier = bootstrap.mutable_stats_config()->mutable_stats_tags()->Add();
    tag_specifier->set_tag_name("test.x");
    tag_specifier->set_fixed_value("xxx");
  });
  initialize();

  // Fixed values are fixed tags that are added on export rather than stored in each stat.
  auto live = test_server_->gauge("server.live");
  EXPECT_EQ(live->value(), 1);
  EXPECT_TRUE(live->tags().empty());

#ifdef ENVOY_ADMIN_FUNCTIONALITY
  BufferingStreamDecoderPtr response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "GET", "/stats?format=prometheus&filter=^server.live$", "",
      Http::CodecType::HTTP1, version_);
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_THAT(response->body(), testing::HasSubstr("envoy_server_live{test_x=\"xxx\"} 1\n"));
#endif
}

TEST_P(StatsIntegrationTest, WithoutCert) {
  initialize();

  EXPECT_EQ(test_server_->gauge("server.days_until_first_cert_expiring")->value(),
            std::numeric_limits<uint32_t>::max());
}

TEST_P(StatsIntegrationTest, WithExpiringCert) {
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* listen_address = bootstrap.mutable_static_resources()
                               ->mutable_listeners(0)
                               ->mutable_address()
                               ->mutable_socket_address();
    listen_address->set_address("0.0.0.0");
    auto* transport_socket = bootstrap.mutable_static_resources()
                                 ->mutable_listeners(0)
                                 ->mutable_filter_chains(0)
                                 ->mutable_transport_socket();
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
    auto* common_tls_context = tls_context.mutable_common_tls_context();
    common_tls_context->add_alpn_protocols(Http::Utility::AlpnNames::get().Http11);

    common_tls_context->mutable_validation_context_sds_secret_config()->set_name(
        "validation_context");
    common_tls_context->add_tls_certificate_sds_secret_configs()->set_name("server_cert");
    transport_socket->set_name("envoy.transport_sockets.tls");
    std::ignore = transport_socket->mutable_typed_config()->PackFrom(tls_context);

    auto* secret = bootstrap.mutable_static_resources()->add_secrets();
    secret->set_name("validation_context");
    auto* validation_context = secret->mutable_validation_context();
    validation_context->mutable_trusted_ca()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/cacert.pem"));
    validation_context->add_verify_certificate_hash(TEST_CLIENT_CERT_HASH);

    secret = bootstrap.mutable_static_resources()->add_secrets();
    secret->set_name("server_cert");
    auto* tls_certificate = secret->mutable_tls_certificate();
    tls_certificate->mutable_certificate_chain()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/servercert.pem"));
    tls_certificate->mutable_private_key()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/serverkey.pem"));
  });

  auto cert_expiry = TestUtility::parseTime(TEST_SERVER_CERT_NOT_AFTER, "%b %d %H:%M:%S %Y GMT");
  auto days_until_expiry = [&cert_expiry]() -> uint64_t {
    return absl::ToInt64Hours(cert_expiry - absl::Now()) / 24;
  };
  // A day can pass between the server setting the gauge and the test reading the time, so the
  // gauge is checked against the days both before the server starts and after it is read.
  const uint64_t days_before = days_until_expiry();
  initialize();
  const uint64_t days = test_server_->gauge("server.days_until_first_cert_expiring")->value();
  EXPECT_THAT(days, testing::AllOf(testing::Ge(days_until_expiry()), testing::Le(days_before)));

  auto actual_cert_expire_time_since_epoch =
      test_server_
          ->gauge("listener.0.0.0.0_0.ssl.certificate.server_cert.expiration_unix_time_seconds")
          ->value();
  EXPECT_EQ(actual_cert_expire_time_since_epoch, absl::ToUnixSeconds(cert_expiry));
}

TEST_P(StatsIntegrationTest, WithExpiredCert) {
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* listen_address = bootstrap.mutable_static_resources()
                               ->mutable_listeners(0)
                               ->mutable_address()
                               ->mutable_socket_address();
    listen_address->set_address("0.0.0.0");
    auto* transport_socket = bootstrap.mutable_static_resources()
                                 ->mutable_listeners(0)
                                 ->mutable_filter_chains(0)
                                 ->mutable_transport_socket();
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
    auto* common_tls_context = tls_context.mutable_common_tls_context();
    common_tls_context->add_alpn_protocols(Http::Utility::AlpnNames::get().Http11);

    common_tls_context->mutable_validation_context_sds_secret_config()->set_name(
        "validation_context");
    common_tls_context->add_tls_certificate_sds_secret_configs()->set_name("server_cert");
    transport_socket->set_name("envoy.transport_sockets.tls");
    std::ignore = transport_socket->mutable_typed_config()->PackFrom(tls_context);

    auto* secret = bootstrap.mutable_static_resources()->add_secrets();
    secret->set_name("validation_context");
    auto* validation_context = secret->mutable_validation_context();
    validation_context->mutable_trusted_ca()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/cacert.pem"));
    validation_context->add_verify_certificate_hash(TEST_CLIENT_CERT_HASH);

    secret = bootstrap.mutable_static_resources()->add_secrets();
    secret->set_name("server_cert");
    auto* tls_certificate = secret->mutable_tls_certificate();
    tls_certificate->mutable_certificate_chain()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/expired_cert.pem"));
    tls_certificate->mutable_private_key()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/expired_key.pem"));
  });

  initialize();
  EXPECT_EQ(test_server_->gauge("server.days_until_first_cert_expiring")->value(), 0);
  auto cert_expiry = TestUtility::parseTime(TEST_EXPIRED__CERT_NOT_AFTER, "%b %d %H:%M:%S %Y GMT");
  EXPECT_EQ(
      test_server_
          ->gauge("listener.0.0.0.0_0.ssl.certificate.server_cert.expiration_unix_time_seconds")
          ->value(),
      absl::ToUnixSeconds(cert_expiry));
}

// Verifies that the stats interface is unchanged whether the stats store derives tags with the
// legacy tag-extraction rules or with the new explicit-tags logic (the tag-friendly scope API).
// Both modes must produce byte-for-byte identical flat names, tag-extracted names and tags for
// every call site that has already been migrated, because any difference is a user-visible break.
//
// The mode is chosen once during server initialization from the
// `envoy.restart_features.enable_stats_explicit_tags` runtime guard, which can only be overridden
// by the static runtime layers of the bootstrap, as `config_helper_.addRuntimeOverride()` does.
//
// A single expected stat: its flat name, the name it should be tag-extracted to, and the tags
// that should be attached to it.
struct StatExpectation {
  std::string name_;
  std::string tag_extracted_name_;
  std::vector<std::pair<std::string, std::string>> tags_;
};

std::vector<std::pair<std::string, std::string>> tagsOf(const Stats::Metric& metric) {
  std::vector<std::pair<std::string, std::string>> tags;
  for (const Stats::Tag& tag : metric.tags()) {
    tags.emplace_back(tag.name_, tag.value_);
  }
  std::sort(tags.begin(), tags.end());
  return tags;
}

void checkExpectation(IntegrationTestServer& server, const StatExpectation& expectation) {
  Stats::CounterSharedPtr counter = server.counter(expectation.name_);
  Stats::GaugeSharedPtr gauge = server.gauge(expectation.name_);
  Stats::ParentHistogramSharedPtr histogram = server.histogram(expectation.name_);
  const Stats::Metric* metric = counter != nullptr ? static_cast<Stats::Metric*>(counter.get())
                                : gauge != nullptr ? static_cast<Stats::Metric*>(gauge.get())
                                                   : static_cast<Stats::Metric*>(histogram.get());
  ASSERT_NE(metric, nullptr) << "no counter, gauge or histogram named '" << expectation.name_
                             << "'";

  EXPECT_EQ(metric->tagExtractedName(), expectation.tag_extracted_name_)
      << " for stat '" << expectation.name_ << "'";
  std::vector<std::pair<std::string, std::string>> expected_tags = expectation.tags_;
  std::sort(expected_tags.begin(), expected_tags.end());
  EXPECT_EQ(tagsOf(*metric), expected_tags) << " for stat '" << expectation.name_ << "'";
}

// Migrating a new scope to the tag-friendly API means adding its stats to `expectations()` below.
class StatsTagsModeIntegrationTest
    : public testing::TestWithParam<std::tuple<Network::Address::IpVersion, bool>>,
      public BaseIntegrationTest {
public:
  StatsTagsModeIntegrationTest() : BaseIntegrationTest(std::get<0>(GetParam())) {}

  static std::string testName(const testing::TestParamInfo<ParamType>& info) {
    return absl::StrCat(TestUtility::ipVersionToString(std::get<0>(info.param)),
                        std::get<1>(info.param) ? "_ExplicitTags" : "_LegacyTags");
  }

  bool explicitTags() const { return std::get<1>(GetParam()); }

  void initialize() override {
    config_helper_.addRuntimeOverride("envoy.restart_features.enable_stats_explicit_tags",
                                      explicitTags() ? "true" : "false");
    BaseIntegrationTest::initialize();
  }

  // The listener stats scope is named after the listener's `stat_prefix`, or after its address if
  // no prefix is configured.
  std::string mainListenerScope() const {
    return version_ == Network::Address::IpVersion::v4 ? "127.0.0.1_0" : "[__1]_0";
  }

  std::vector<StatExpectation> expectations() const {
    const std::string& cluster_name = Config::TagNames::get().CLUSTER_NAME;
    const std::string& hcm_prefix = Config::TagNames::get().HTTP_CONN_MANAGER_PREFIX;
    const std::string& listener_address = Config::TagNames::get().LISTENER_ADDRESS;
    const std::string& mirror_prefix = Config::TagNames::get().MIRROR_PREFIX;
    const std::string& response_code_class = Config::TagNames::get().RESPONSE_CODE_CLASS;
    const std::string& tcp_prefix = Config::TagNames::get().TCP_PREFIX;
    const std::string& transport_socket_match = Config::TagNames::get().TRANSPORT_SOCKET_MATCH;
    const std::string& worker_id = Config::TagNames::get().WORKER_ID;
    const std::string& xds_resource_name = Config::TagNames::get().XDS_RESOURCE_NAME;

    return {
        // Cluster scope, `source/common/upstream/upstream_impl.cc`.
        {"cluster.cluster_0.upstream_cx_total",
         "cluster.upstream_cx_total",
         {{cluster_name, "cluster_0"}}},
        {"cluster.cluster_0.membership_total",
         "cluster.membership_total",
         {{cluster_name, "cluster_0"}}},
        // Transport socket match scope, `source/common/upstream/transport_socket_match_impl.cc`.
        {"cluster.cluster_0.transport_socket.default.match_total",
         "cluster.transport_socket.match_total",
         {{cluster_name, "cluster_0"}, {transport_socket_match, "default"}}},
        // Listener scope keyed by address, `source/common/listener_manager/listener_impl.cc`.
        {absl::StrCat("listener.", mainListenerScope(), ".downstream_cx_total"),
         "listener.downstream_cx_total",
         {{listener_address, mainListenerScope()}}},
        // The same scope, but keyed by the listener's `stat_prefix` instead of its address.
        {"listener.tcp_listener.downstream_cx_total",
         "listener.downstream_cx_total",
         {{listener_address, "tcp_listener"}}},
#ifdef ENVOY_ADMIN_FUNCTIONALITY
        // The admin listener is deliberately excluded from listener address tagging, in both the
        // legacy extraction rules and the explicit-tags scope.
        {"listener.admin.downstream_cx_total", "listener.admin.downstream_cx_total", {}},
#endif
        // TCP proxy scope, `source/common/tcp_proxy/tcp_proxy.cc`.
        {"tcp.tcp_stats.downstream_cx_total",
         "tcp.downstream_cx_total",
         {{tcp_prefix, "tcp_stats"}}},
        // HTTP connection manager scope, `source/common/http/conn_manager_impl.cc`. The stats of
        // the connection manager itself live at the root, and its listener stats live in the
        // listener's scope, where they carry the listener's tag as well. Note the leaf names below
        // deliberately avoid the '_rq_<code>' forms, which carry response code tags of their own.
        {"http.config_test.downstream_rq_total",
         "http.downstream_rq_total",
         {{hcm_prefix, "config_test"}}},
        {"http.config_test.downstream_cx_total",
         "http.downstream_cx_total",
         {{hcm_prefix, "config_test"}}},
        {"http.config_test.tracing.random_sampling",
         "http.tracing.random_sampling",
         {{hcm_prefix, "config_test"}}},
        {absl::StrCat("listener.", mainListenerScope(),
                      ".http.config_test.downstream_rq_completed"),
         "listener.http.downstream_rq_completed",
         {{listener_address, mainListenerScope()}, {hcm_prefix, "config_test"}}},
        // The response code class is a tag of its own, so the flat name keeps the class while the
        // tag-extracted name drops it. This holds both for the connection manager's own stats and
        // for its listener stats.
        {"http.config_test.downstream_rq_2xx",
         "http.downstream_rq_xx",
         {{hcm_prefix, "config_test"}, {response_code_class, "2"}}},
        {"http.config_test.downstream_rq_5xx",
         "http.downstream_rq_xx",
         {{hcm_prefix, "config_test"}, {response_code_class, "5"}}},
        {absl::StrCat("listener.", mainListenerScope(), ".http.config_test.downstream_rq_2xx"),
         "listener.http.downstream_rq_xx",
         {{listener_address, mainListenerScope()},
          {hcm_prefix, "config_test"},
          {response_code_class, "2"}}},
#ifdef ENVOY_ADMIN_FUNCTIONALITY
        {"listener.admin.http.admin.downstream_rq_2xx",
         "listener.admin.http.downstream_rq_xx",
         {{hcm_prefix, "admin"}, {response_code_class, "2"}}},
#endif
        // The router filter, `source/common/router/router.cc`. Its own stats are created in the
        // connection manager's scope, while its virtual host and route level stats stay at the
        // root.
        {"http.config_test.no_route", "http.no_route", {{hcm_prefix, "config_test"}}},
        {"http.config_test.rq_total", "http.rq_total", {{hcm_prefix, "config_test"}}},
#ifdef ENVOY_ADMIN_FUNCTIONALITY
        // The admin listener runs a connection manager too, with 'admin' as its stat prefix. As
        // with the listener address, the admin listener scope itself is not tagged.
        {"http.admin.downstream_rq_total", "http.downstream_rq_total", {{hcm_prefix, "admin"}}},
        {"listener.admin.http.admin.downstream_rq_completed",
         "listener.admin.http.downstream_rq_completed",
         {{hcm_prefix, "admin"}}},
#endif
        // Request mirror policy scope, `source/common/router/config_impl.cc`.
        {"mirror.mirror_stats.rq_sampled", "mirror.rq_sampled", {{mirror_prefix, "mirror_stats"}}},
        {"mirror.mirror_stats.rq_started", "mirror.rq_started", {{mirror_prefix, "mirror_stats"}}},
        // A stat prefix containing dots is a single tag value.
        {"mirror.dotted.mirror_stats.rq_sampled",
         "mirror.rq_sampled",
         {{mirror_prefix, "dotted.mirror_stats"}}},
        // Per-thread scopes of the worker id migration: a worker thread's 'worker_<id>' segment
        // carries the envoy.worker_id tag and tag-extracts to a literal 'worker', while the main
        // thread's name stays a plain, untagged segment.
        // Dispatcher histograms, `source/common/event/dispatcher_impl.cc`.
        {"server.dispatcher.loop_duration_us", "server.dispatcher.loop_duration_us", {}},
        {"listener_manager.worker_0.dispatcher.loop_duration_us",
         "listener_manager.worker.dispatcher.loop_duration_us",
         {{worker_id, "0"}}},
        // Thread local cluster manager gauges, `source/common/upstream/cluster_manager_impl.cc`.
        {"thread_local_cluster_manager.main_thread.clusters_inflated",
         "thread_local_cluster_manager.main_thread.clusters_inflated",
         {}},
        {"thread_local_cluster_manager.worker_0.clusters_inflated",
         "thread_local_cluster_manager.worker.clusters_inflated",
         {{worker_id, "0"}}},
        // Per-handler listener stats, `source/server/active_listener_base.h`. The admin listener
        // is served from the main thread, so its handler contributes no worker tag.
        {absl::StrCat("listener.", mainListenerScope(), ".worker_0.downstream_cx_total"),
         "listener.worker.downstream_cx_total",
         {{listener_address, mainListenerScope()}, {worker_id, "0"}}},
#ifdef ENVOY_ADMIN_FUNCTIONALITY
        {"listener.admin.main_thread.downstream_cx_total",
         "listener.admin.main_thread.downstream_cx_total",
         {}},
#endif
        // Per-thread watchdog counters, `source/server/guarddog_impl.cc`.
        {"server.main_thread.watchdog_miss", "server.main_thread.watchdog_miss", {}},
        {"server.worker_0.watchdog_miss", "server.worker.watchdog_miss", {{worker_id, "0"}}},
        // SDS scope, `source/common/secret/sds_api.cc`.
        {"sds.server_cert.key_rotation_failed",
         "sds.key_rotation_failed",
         {{xds_resource_name, "server_cert"}}},
        {"sds.server_cert.update_success",
         "sds.update_success",
         {{xds_resource_name, "server_cert"}}},
#ifdef ENVOY_GOOGLE_GRPC
        // Google gRPC client scope, `source/common/grpc/async_client_manager_impl.cc`. Only the
        // Google gRPC client uses this scope, so it is absent from builds that leave it out.
        {"grpc.grpc_stats.google_grpc_client_creation",
         "grpc.google_grpc_client_creation",
         {{Config::TagNames::get().GOOGLE_GRPC_CLIENT_PREFIX, "grpc_stats"}}},
        {"grpc.grpc_stats.streams_total",
         "grpc.streams_total",
         {{Config::TagNames::get().GOOGLE_GRPC_CLIENT_PREFIX, "grpc_stats"}}},
#endif
    };
  }
};

INSTANTIATE_TEST_SUITE_P(
    IpVersionsAndTagsMode, StatsTagsModeIntegrationTest,
    testing::Combine(testing::ValuesIn(TestEnvironment::getIpVersionsForTest()), testing::Bool()),
    StatsTagsModeIntegrationTest::testName);

TEST_P(StatsTagsModeIntegrationTest, DefaultTagsAndNamesAreIdenticalInBothModes) {
  // A filesystem-backed SDS secret, so that the server creates an `sds.<resource name>.` scope.
  const std::string secret_path = TestEnvironment::writeStringToFileForTest(
      "stats_tags_mode_secret.yaml",
      fmt::format(R"EOF(
resources:
- "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.Secret
  name: server_cert
  tls_certificate:
    certificate_chain:
      filename: "{}"
    private_key:
      filename: "{}"
)EOF",
                  TestEnvironment::runfilesPath("test/config/integration/certs/servercert.pem"),
                  TestEnvironment::runfilesPath("test/config/integration/certs/serverkey.pem")));

  config_helper_.addConfigModifier([this, secret_path](
                                       envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    // Dispatcher stats are off by default; enable them so the per-thread dispatcher histograms
    // exist.
    bootstrap.set_enable_dispatcher_stats(true);

    // Serve the default listener over TLS with a dynamic secret, which creates the SDS scope.
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
    auto* sds_secret_config =
        tls_context.mutable_common_tls_context()->add_tls_certificate_sds_secret_configs();
    sds_secret_config->set_name("server_cert");
    sds_secret_config->mutable_sds_config()->mutable_path_config_source()->set_path(secret_path);
    auto* transport_socket = bootstrap.mutable_static_resources()
                                 ->mutable_listeners(0)
                                 ->mutable_filter_chains(0)
                                 ->mutable_transport_socket();
    transport_socket->set_name("envoy.transport_sockets.tls");
    std::ignore = transport_socket->mutable_typed_config()->PackFrom(tls_context);

    // A second listener running a TCP proxy, which creates the `tcp.<stat prefix>.` scope. Its
    // `stat_prefix` also exercises the non-address flavor of the listener stats scope.
    auto* listener = bootstrap.mutable_static_resources()->add_listeners();
    listener->set_name("tcp_listener");
    listener->set_stat_prefix("tcp_listener");
    auto* socket_address = listener->mutable_address()->mutable_socket_address();
    socket_address->set_address(Network::Test::getLoopbackAddressString(version_));
    socket_address->set_port_value(0);
    envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy tcp_proxy;
    tcp_proxy.set_stat_prefix("tcp_stats");
    tcp_proxy.set_cluster("cluster_0");
    auto* filter = listener->add_filter_chains()->add_filters();
    filter->set_name("envoy.filters.network.tcp_proxy");
    std::ignore = filter->mutable_typed_config()->PackFrom(tcp_proxy);

#ifdef ENVOY_GOOGLE_GRPC
    // A stats sink backed by a Google gRPC client, which creates the `grpc.<stat prefix>.` scope
    // (and its stats) while the sink is being built during server startup. The target is never
    // expected to accept a connection; the stats under test are created when the client itself is
    // constructed, not when it streams.
    auto* metrics_sink = bootstrap.add_stats_sinks();
    metrics_sink->set_name("envoy.stat_sinks.metrics_service");
    envoy::config::metrics::v3::MetricsServiceConfig metrics_config;
    auto* google_grpc = metrics_config.mutable_grpc_service()->mutable_google_grpc();
    google_grpc->set_target_uri(
        absl::StrCat(Network::Test::getLoopbackAddressUrlString(version_), ":1"));
    google_grpc->set_stat_prefix("grpc_stats");
    metrics_config.set_transport_api_version(envoy::config::core::v3::ApiVersion::V3);
    std::ignore = metrics_sink->mutable_typed_config()->PackFrom(metrics_config);
#endif
  });

  // Request mirror policies with a stat prefix, which create the `mirror.<stat prefix>.` scopes.
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* route = hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);
        for (const std::string stat_prefix : {"mirror_stats", "dotted.mirror_stats"}) {
          auto* mirror_policy = route->mutable_route()->add_request_mirror_policies();
          mirror_policy->set_cluster("cluster_0");
          mirror_policy->set_stat_prefix(stat_prefix);
        }
      });

  initialize();

  // Sanity check that the parameterized mode really took effect; otherwise both params
  // would silently be testing the same thing.
  auto* store = dynamic_cast<Stats::ThreadLocalStoreImpl*>(&test_server_->statStore());
  ASSERT_NE(store, nullptr);
  EXPECT_EQ(store->useExplicitTags(), explicitTags());

  // The watchdog counters and the dispatcher histograms are created on their own threads, so wait
  // for them before checking the expectations. Waiting for a histogram's samples also proves it
  // exists.
  test_server_->waitForCounterExists("server.main_thread.watchdog_miss");
  test_server_->waitForCounterExists("server.worker_0.watchdog_miss");
  test_server_->waitUntilHistogramHasSamples("server.dispatcher.loop_duration_us");
  test_server_->waitUntilHistogramHasSamples(
      "listener_manager.worker_0.dispatcher.loop_duration_us");

  for (const StatExpectation& expectation : expectations()) {
    checkExpectation(*test_server_, expectation);
  }
}

// Verifies that the stats an HTTP request produces are unchanged whether the stats store derives
// tags with the legacy tag-extraction rules or with the explicit-tags logic. The suite above only
// covers stats that exist at startup; these are created on the request path, so a real request has
// to flow through the connection manager first.
class HttpStatsTagsModeIntegrationTest
    : public testing::TestWithParam<std::tuple<Network::Address::IpVersion, bool>>,
      public HttpIntegrationTest {
public:
  HttpStatsTagsModeIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, std::get<0>(GetParam())) {}

  static std::string testName(const testing::TestParamInfo<ParamType>& info) {
    return absl::StrCat(TestUtility::ipVersionToString(std::get<0>(info.param)),
                        std::get<1>(info.param) ? "_ExplicitTags" : "_LegacyTags");
  }

  bool explicitTags() const { return std::get<1>(GetParam()); }

  void initialize() override {
    config_helper_.addRuntimeOverride("envoy.restart_features.enable_stats_explicit_tags",
                                      explicitTags() ? "true" : "false");
    HttpIntegrationTest::initialize();
  }
};

INSTANTIATE_TEST_SUITE_P(
    IpVersionsAndTagsMode, HttpStatsTagsModeIntegrationTest,
    testing::Combine(testing::ValuesIn(TestEnvironment::getIpVersionsForTest()), testing::Bool()),
    HttpStatsTagsModeIntegrationTest::testName);

TEST_P(HttpStatsTagsModeIntegrationTest, RequestStatsTagsAndNamesAreIdenticalInBothModes) {
  initialize();

  // Sanity check that the parameterized mode really took effect.
  auto* store = dynamic_cast<Stats::ThreadLocalStoreImpl*>(&test_server_->statStore());
  ASSERT_NE(store, nullptr);
  EXPECT_EQ(store->useExplicitTags(), explicitTags());

  // An iOS user agent, so that the per-device user agent stats are created.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  const Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                       {":path", "/test/long/url"},
                                                       {":scheme", "http"},
                                                       {":authority", "host"},
                                                       {"user-agent", "aaa iOS bbb"}};
  auto response = sendRequestAndWaitForResponse(request_headers, 0, default_response_headers_, 0);
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  codec_client_->close();

  const std::string& hcm_prefix = Config::TagNames::get().HTTP_CONN_MANAGER_PREFIX;
  const std::string& http_user_agent = Config::TagNames::get().HTTP_USER_AGENT;
  const std::string& response_code_class = Config::TagNames::get().RESPONSE_CODE_CLASS;

  test_server_->waitForCounter("http.config_test.downstream_rq_2xx", testing::Eq(1));

  const std::vector<StatExpectation> expectations{
      // The response code class of the request that just completed, both on the connection
      // manager's own stats and on its listener stats.
      {"http.config_test.downstream_rq_2xx",
       "http.downstream_rq_xx",
       {{hcm_prefix, "config_test"}, {response_code_class, "2"}}},
      // The user agent stats, `source/common/http/user_agent.cc`, which are only created once a
      // request with a recognized device arrives.
      {"http.config_test.user_agent.ios.downstream_cx_total",
       "http.user_agent.downstream_cx_total",
       {{hcm_prefix, "config_test"}, {http_user_agent, "ios"}}},
      {"http.config_test.user_agent.ios.downstream_rq_total",
       "http.user_agent.downstream_rq_total",
       {{hcm_prefix, "config_test"}, {http_user_agent, "ios"}}},
  };
  for (const StatExpectation& expectation : expectations) {
    checkExpectation(*test_server_, expectation);
  }

  // The user agent histogram is neither a counter nor a gauge, so it is checked directly.
  const Stats::ParentHistogramSharedPtr histogram =
      test_server_->histogram("http.config_test.user_agent.ios.downstream_cx_length_ms");
  ASSERT_NE(histogram, nullptr);
  EXPECT_EQ(histogram->tagExtractedName(), "http.user_agent.downstream_cx_length_ms");
  const std::vector<std::pair<std::string, std::string>> expected_histogram_tags{
      {hcm_prefix, "config_test"}, {http_user_agent, "ios"}};
  EXPECT_EQ(tagsOf(*histogram), expected_histogram_tags);
}

// TODO(cmluciano) Refactor once https://github.com/envoyproxy/envoy/issues/5624 is solved
// TODO(cmluciano) Add options to measure multiple workers & without stats
// This class itself does not add additional tests. It is a helper for use in other tests measuring
// cluster overhead.
class ClusterMemoryTestHelper : public BaseIntegrationTest {
public:
  ClusterMemoryTestHelper()
      : BaseIntegrationTest(testing::TestWithParam<Network::Address::IpVersion>::GetParam()) {
    use_real_stats_ = true;
  }

  static size_t computeMemoryDelta(int initial_num_clusters, int initial_num_hosts,
                                   int final_num_clusters, int final_num_hosts, bool allow_stats) {
    // Use the same number of fake upstreams for both helpers in order to exclude memory overhead
    // added by the fake upstreams.
    int fake_upstreams_count = 1 + final_num_clusters * final_num_hosts;

    size_t initial_memory;
    {
      ClusterMemoryTestHelper helper;
      helper.setUpstreamCount(fake_upstreams_count);
      helper.skipPortUsageValidation();
      initial_memory =
          helper.clusterMemoryHelper(initial_num_clusters, initial_num_hosts, allow_stats);
    }

    ClusterMemoryTestHelper helper;
    helper.setUpstreamCount(fake_upstreams_count);
    return helper.clusterMemoryHelper(final_num_clusters, final_num_hosts, allow_stats) -
           initial_memory;
  }

private:
  /**
   * @param num_clusters number of clusters appended to bootstrap_config
   * @param allow_stats if false, enable set_reject_all in stats_config
   * @return size_t the total memory allocated
   */
  size_t clusterMemoryHelper(int num_clusters, int num_hosts, bool allow_stats) {
    Memory::TestUtil::MemoryTest memory_test;
    config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      if (!allow_stats) {
        bootstrap.mutable_stats_config()->mutable_stats_matcher()->set_reject_all(true);
      }
      for (int i = 1; i < num_clusters; ++i) {
        auto* cluster = bootstrap.mutable_static_resources()->add_clusters();
        cluster->set_name(absl::StrCat("cluster_", i));
      }

      for (int i = 0; i < num_clusters; ++i) {
        auto* cluster = bootstrap.mutable_static_resources()->mutable_clusters(i);
        for (int j = 0; j < num_hosts; ++j) {
          auto* host = cluster->mutable_load_assignment()
                           ->mutable_endpoints(0)
                           ->add_lb_endpoints()
                           ->mutable_endpoint()
                           ->mutable_address();
          auto* socket_address = host->mutable_socket_address();
          socket_address->set_protocol(envoy::config::core::v3::SocketAddress::TCP);
          socket_address->set_address("0.0.0.0");
        }
      }
    });
    initialize();

    return memory_test.consumedBytes();
  }
};

class ClusterMemoryTestRunner : public testing::TestWithParam<Network::Address::IpVersion> {
protected:
  ClusterMemoryTestRunner()
      : ip_version_(testing::TestWithParam<Network::Address::IpVersion>::GetParam()) {}

  Network::Address::IpVersion ip_version_;
};

INSTANTIATE_TEST_SUITE_P(IpVersions, ClusterMemoryTestRunner,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(ClusterMemoryTestRunner, MemoryLargeClusterSize) {
  // A unique instance of ClusterMemoryTest allows for multiple runs of Envoy with
  // differing configuration. This is necessary for measuring the memory consumption
  // between the different instances within the same test.
  const size_t m100 = ClusterMemoryTestHelper::computeMemoryDelta(1, 0, 101, 0, true);
  const size_t m_per_cluster = (m100) / 100;

  // Note: if you are increasing this golden value because you are adding a
  // stat, please confirm that this will be generally useful to most Envoy
  // users. Otherwise you are adding to the per-cluster memory overhead, which
  // will be significant for Envoy installations that are massively
  // multi-tenant.
  //
  // History of golden values:
  //
  // Date        PR       Bytes Per Cluster   Notes
  //                      exact upper-bound
  // ----------  -----    -----------------   -----
  // 2019/08/09  7882     35489       36000   Initial version
  // 2019/09/02  8118     34585       34500   Share symbol-tables in cluster/host stats.
  // 2019/09/16  8100     34585       34500   Add transport socket matcher in cluster.
  // 2019/09/25  8226     34777       35000   dns: enable dns failure refresh rate configuration
  // 2019/09/30  8354     34969       35000   Implement transport socket match.
  // 2019/10/17  8537     34966       35000   add new enum value HTTP3
  // 2019/10/17  8484     34998       35000   stats: add unit support to histogram
  // 2019/11/01  8859     35221       36000   build: switch to libc++ by default
  // 2019/11/15  9040     35029       35500   build: update protobuf to 3.10.1
  // 2019/11/15  9031     35061       35500   upstream: track whether cluster is local
  // 2019/12/10  8779     35053       35000   use var-length coding for name lengths
  // 2020/01/07  9069     35548       35700   upstream: Implement retry concurrency budgets
  // 2020/01/07  9564     35580       36000   RefcountPtr for CentralCache.
  // 2020/01/09  8889     35644       36000   api: add UpstreamHttpProtocolOptions message
  // 2019/01/09  9227     35772       36500   router: per-cluster histograms w/ timeout budget
  // 2020/01/12  9633     35932       36500   config: support recovery of original message when
  //                                          upgrading.
  // 2020/03/16  9964     36220       36800   http2: support custom SETTINGS parameters.
  // 2020/03/24  10501    36300       36800   upstream: upstream_rq_retry_limit_exceeded.
  // 2020/04/02  10624    35564       36000   Use 100 clusters rather than 1000 to avoid timeouts
  // 2020/04/07  10661    35557       36000   fix clang tidy on master
  // 2020/04/23  10531    36281       36800   http: max stream duration upstream support.
  // 2020/04/23  10661    36537       37000   per-listener connection limits
  // 2020/05/05  10908    36345       36800   router: add InternalRedirectPolicy and predicate
  // 2020/05/13  10531    36537       36800   Refactor resource manager
  // 2020/05/20  11223    36603       36800   Add primary clusters tracking to cluster manager.
  // 2020/06/10  11561    36603       36923   Make upstreams pluggable
  // 2020/06/29  11751    36827       38000   Improve time complexity of removing callback handle.
  // 2020/07/07  11252    37083       38000   Introduce Least Request LB active request bias config
  // 2020/07/15  11748    37115       38000   Stream error on invalid messaging
  // 2020/07/20  11559    36859       38000   stats: add histograms for request/response headers
  //                                          and body sizes.
  // 2020/07/21  12034    36923       38000   Add configurable histogram buckets.
  // 2020/07/31  12035    37114       38000   Init manager store unready targets in hash map.
  // 2020/08/10  12275    37061       38000   Re-organize tls histogram maps to improve continuity.
  // 2020/08/11  12202    37061       38500   router: add new retry back-off strategy
  // 2020/09/11  12973                38993   upstream: predictive preconnect
  // 2020/10/02  13251                39326   switch to google tcmalloc
  // 2021/08/15  17290                40349   add all host map to priority set for fast host
  //                                          searching
  // 2021/08/18  13176    40577       40700   Support slow start mode
  // 2022/03/14                       42000   Fix test flakes
  // 2022/10/27                       44000   Update tcmalloc
  // 2025/07/28  40266    44299       44500   Add request_count_ field to ActiveClient
  // 2026/01/23           44528       45000   Fix test flakes
  // 2026/02/13  43467    45575       46000   Update tcmalloc to 12f2552 (2025-09-27)
  // 2026/02/22           46519       47000   Coalesce LB rebuilds during batch updates
  // 2026/05/13  44147    47086       47500   Retry budget interval state
  // 2026/08/07           47586       48000   Fix test flakes

  // Note: when adjusting this value: EXPECT_MEMORY_EQ is active only in CI
  // 'release' builds, where we control the platform and tool-chain. So you
  // will need to find the correct value only after failing CI and looking
  // at the logs.
  //
  // On a local clang8/libstdc++/linux flow, the memory usage was observed in
  // June 2019 to be 64 bytes higher than it is in CI/release. Your mileage may
  // vary.
  //
  // If you encounter a failure here, please see
  // https://github.com/envoyproxy/envoy/blob/main/source/docs/stats.md#stats-memory-tests
  // for details on how to fix.

  EXPECT_MEMORY_LE(m_per_cluster, 48000); // Round up to allow platform variations.
}

TEST_P(ClusterMemoryTestRunner, MemoryLargeHostSizeWithStats) {
  // A unique instance of ClusterMemoryTest allows for multiple runs of Envoy with
  // differing configuration. This is necessary for measuring the memory consumption
  // between the different instances within the same test.
  const size_t m100 = ClusterMemoryTestHelper::computeMemoryDelta(1, 1, 1, 101, true);
  const size_t m_per_host = (m100) / 100;

  // Note: if you are increasing this golden value because you are adding a
  // stat, please confirm that this will be generally useful to most Envoy
  // users. Otherwise you are adding to the per-host memory overhead, which
  // will be significant for Envoy installations configured to talk to large
  // numbers of hosts.
  //
  // History of golden values:
  //
  // Date        PR       Bytes Per Host      Notes
  //                      exact upper-bound
  // ----------  -----    -----------------   -----
  // 2019/09/09  8189     2739         3100   Initial per-host memory snapshot
  // 2019/09/10  8216     1283         1315   Use primitive counters for host stats
  // 2019/11/01  8859     1299         1315   build: switch to libc++ by default
  // 2019/11/12  8998     1299         1350   test: adjust memory limit for macOS
  // 2019/11/15  9040     1283         1350   build: update protobuf to 3.10.1
  // 2020/01/13  9663     1619         1655   api: deprecate hosts in Cluster.
  // 2020/02/13  10042    1363         1655   Metadata object are shared across different clusters
  //                                          and hosts.
  // 2020/04/02  10624    1380         1655   Use 100 clusters rather than 1000 to avoid timeouts
  // 2020/09/10                        2000   Reduce flakes
  // 2020/03/23                        3000   Reduce flakes
  // 2023/07/21                        3005   Additional 4 bytes for new health status
  // 2023/07/21                        3500   Workaround CI flake pending resolution of #28793

  // Note: when adjusting this value: EXPECT_MEMORY_EQ is active only in CI
  // 'release' builds, where we control the platform and tool-chain. So you
  // will need to find the correct value only after failing CI and looking
  // at the logs.
  //
  // If you encounter a failure here, please see
  // https://github.com/envoyproxy/envoy/blob/main/source/docs/stats.md#stats-memory-tests
  // for details on how to fix.
  //
  // We only run the exact test for ipv6 because ipv4 in some cases may allocate a
  // different number of bytes. We still run the approximate test.
  if (ip_version_ != Network::Address::IpVersion::v6) {
    // https://github.com/envoyproxy/envoy/issues/12209
    // EXPECT_MEMORY_EQ(m_per_host, 1380);
  }
  EXPECT_MEMORY_LE(m_per_host, 3500); // Round up to allow platform variations.
}

TEST_P(HttpStatsTagsModeIntegrationTest, RouterAndUpstreamFilterStatsAreIdenticalInBothModes) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto& router_filter = *hcm.mutable_http_filters()->rbegin();
        ASSERT_EQ(router_filter.name(), "envoy.filters.http.router");
        envoy::extensions::filters::http::router::v3::Router router;
        std::ignore = router_filter.typed_config().UnpackTo(&router);

        // Creates its stats with statsPrefixScopeOr() and statsPrefixOr().
        auto* stats_prefix_filter = router.add_upstream_http_filters();
        stats_prefix_filter->set_name("stats-prefix-filter");
        std::ignore = stats_prefix_filter->mutable_typed_config()->PackFrom(
            test::integration::filters::StatsPrefixFilterConfig());

        auto* codec_filter = router.add_upstream_http_filters();
        codec_filter->set_name("envoy.filters.http.upstream_codec");
        std::ignore = codec_filter->mutable_typed_config()->PackFrom(
            envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec());

        std::ignore = router_filter.mutable_typed_config()->PackFrom(router);
      });
  initialize();

  auto* store = dynamic_cast<Stats::ThreadLocalStoreImpl*>(&test_server_->statStore());
  ASSERT_NE(store, nullptr);
  EXPECT_EQ(store->useExplicitTags(), explicitTags());

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  codec_client_->close();

  test_server_->waitForCounter("http.config_test.rq_total", testing::Eq(1));
  test_server_->waitForCounter("http.config_test.stats_prefix_filter.rq_total", testing::Eq(1));
  // The upstream filter prefix used to lose its trailing dot.
  EXPECT_EQ(nullptr, test_server_->counter("http.config_teststats_prefix_filter.rq_total"));

  const std::string& hcm_prefix = Config::TagNames::get().HTTP_CONN_MANAGER_PREFIX;
  const std::vector<StatExpectation> expectations{
      {"http.config_test.rq_total", "http.rq_total", {{hcm_prefix, "config_test"}}},
      {"http.config_test.no_route", "http.no_route", {{hcm_prefix, "config_test"}}},
      {"http.config_test.rq_direct_response",
       "http.rq_direct_response",
       {{hcm_prefix, "config_test"}}},
      {"http.config_test.stats_prefix_filter.rq_total",
       "http.stats_prefix_filter.rq_total",
       {{hcm_prefix, "config_test"}}},
  };
  for (const StatExpectation& expectation : expectations) {
    checkExpectation(*test_server_, expectation);
  }
}

TEST_P(StatsTagsModeIntegrationTest, CliStatsTagsAreExportedInBothModes) {
  cli_stats_tags_ = {{"clitag", "clivalue"}};
  initialize();

  auto* store = dynamic_cast<Stats::ThreadLocalStoreImpl*>(&test_server_->statStore());
  ASSERT_NE(store, nullptr);
  EXPECT_EQ(store->useExplicitTags(), explicitTags());

  // The CLI tag is a global tag added on export, not stored in each stat.
  checkExpectation(*test_server_, {"cluster.cluster_0.upstream_cx_total",
                                   "cluster.upstream_cx_total",
                                   {{Config::TagNames::get().CLUSTER_NAME, "cluster_0"}}});
  checkExpectation(*test_server_, {"server.live", "server.live", {}});

#ifdef ENVOY_ADMIN_FUNCTIONALITY
  BufferingStreamDecoderPtr response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "GET", "/stats/prometheus", "", Http::CodecType::HTTP1, version_);
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_THAT(response->body(),
              testing::HasSubstr("envoy_cluster_upstream_cx_total{clitag=\"clivalue\","
                                 "envoy_cluster_name=\"cluster_0\"} 0\n"));
  EXPECT_THAT(response->body(),
              testing::HasSubstr("envoy_http_downstream_rq_total{clitag=\"clivalue\","
                                 "envoy_http_conn_manager_prefix=\"config_test\"} 0\n"));
  EXPECT_THAT(response->body(), testing::HasSubstr("envoy_server_live{clitag=\"clivalue\"} 1\n"));
#endif
}

} // namespace
} // namespace Envoy
