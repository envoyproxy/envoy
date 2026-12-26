#include <string>

#include "envoy/common/exception.h"
#include "envoy/config/metrics/v3/stats.pb.h"

#include "source/common/config/well_known_names.h"
#include "source/common/stats/tag_extractor_impl.h"
#include "source/common/stats/tag_producer_impl.h"

#include "test/test_common/utility.h"

#include "gtest/gtest.h"

using ::testing::ElementsAre;

namespace Envoy {
namespace Stats {

TEST(TagExtractorTest, TwoSubexpressions) {
  TagExtractorStdRegexImpl tag_extractor("cluster_name", "^cluster\\.((.+?)\\.)");
  EXPECT_EQ("cluster_name", tag_extractor.name());
  std::string name = "cluster.test_cluster.upstream_cx_total";
  TagVector tags;
  IntervalSetImpl<size_t> remove_characters;
  TagExtractionContext tag_extraction_context(name);
  ASSERT_TRUE(tag_extractor.extractTag(tag_extraction_context, tags, remove_characters));
  std::string tag_extracted_name = StringUtil::removeCharacters(name, remove_characters);
  EXPECT_EQ("cluster.upstream_cx_total", tag_extracted_name);
  ASSERT_EQ(1, tags.size());
  EXPECT_EQ("test_cluster", tags.at(0).value_);
  EXPECT_EQ("cluster_name", tags.at(0).name_);
}

TEST(TagExtractorTest, RE2Variants) {
  TagExtractorRe2Impl tag_extractor("cluster_name", "^cluster\\.(([^\\.]+)\\.).*");
  EXPECT_EQ("cluster_name", tag_extractor.name());
  std::string name = "cluster.test_cluster.upstream_cx_total";
  TagVector tags;
  IntervalSetImpl<size_t> remove_characters;
  TagExtractionContext tag_extraction_context(name);
  ASSERT_TRUE(tag_extractor.extractTag(tag_extraction_context, tags, remove_characters));
  std::string tag_extracted_name = StringUtil::removeCharacters(name, remove_characters);
  EXPECT_EQ("cluster.upstream_cx_total", tag_extracted_name);
  ASSERT_EQ(1, tags.size());
  EXPECT_EQ("test_cluster", tags.at(0).value_);
  EXPECT_EQ("cluster_name", tags.at(0).name_);
}

TEST(TagExtractorTest, SingleSubexpression) {
  TagExtractorStdRegexImpl tag_extractor("listner_port", "^listener\\.(\\d+?\\.)");
  std::string name = "listener.80.downstream_cx_total";
  TagVector tags;
  IntervalSetImpl<size_t> remove_characters;
  TagExtractionContext tag_extraction_context(name);
  ASSERT_TRUE(tag_extractor.extractTag(tag_extraction_context, tags, remove_characters));
  std::string tag_extracted_name = StringUtil::removeCharacters(name, remove_characters);
  EXPECT_EQ("listener.downstream_cx_total", tag_extracted_name);
  ASSERT_EQ(1, tags.size());
  EXPECT_EQ("80.", tags.at(0).value_);
  EXPECT_EQ("listner_port", tags.at(0).name_);
}

TEST(TagExtractorTest, substrMismatch) {
  TagExtractorStdRegexImpl tag_extractor("listner_port", "^listener\\.(\\d+?\\.)\\.foo\\.",
                                         ".foo.");
  EXPECT_TRUE(tag_extractor.substrMismatch("listener.80.downstream_cx_total"));
  EXPECT_FALSE(tag_extractor.substrMismatch("listener.80.downstream_cx_total.foo.bar"));
}

TEST(TagExtractorTest, noSubstrMismatch) {
  TagExtractorStdRegexImpl tag_extractor("listner_port", "^listener\\.(\\d+?\\.)\\.foo\\.");
  EXPECT_FALSE(tag_extractor.substrMismatch("listener.80.downstream_cx_total"));
  EXPECT_FALSE(tag_extractor.substrMismatch("listener.80.downstream_cx_total.foo.bar"));
}

TEST(TagExtractorTest, EmptyName) {
  EXPECT_EQ(
      TagExtractorStdRegexImpl::createTagExtractor("", "^listener\\.(\\d+?\\.)").status().message(),
      "tag_name cannot be empty");
}

TEST(TagExtractorTest, BadRegex) {
  EXPECT_THROW_WITH_REGEX(
      TagExtractorStdRegexImpl::createTagExtractor("cluster_name", "+invalid").IgnoreError(),
      EnvoyException, "Invalid regex '\\+invalid':");
}

class DefaultTagRegexTester {
public:
  DefaultTagRegexTester()
      : tag_extractors_(std::move(
            TagProducerImpl::createTagProducer(envoy::config::metrics::v3::StatsConfig(), tags_)
                .value())) {}

  void testRegex(const std::string& stat_name, const std::string& expected_tag_extracted_name,
                 const TagVector& expected_tags) {

    // Test forward iteration through the regexes
    TagVector tags;
    const std::string tag_extracted_name = tag_extractors_->produceTags(stat_name, tags);

    auto cmp = [](const Tag& lhs, const Tag& rhs) {
      return lhs.name_ == rhs.name_ && lhs.value_ == rhs.value_;
    };

    EXPECT_EQ(expected_tag_extracted_name, tag_extracted_name);
    ASSERT_EQ(expected_tags.size(), tags.size())
        << fmt::format("Stat name '{}' did not produce the expected number of tags", stat_name);
    EXPECT_TRUE(std::is_permutation(expected_tags.begin(), expected_tags.end(), tags.begin(), cmp))
        << fmt::format("Stat name '{}' did not produce the expected tags", stat_name);

    // Reverse iteration through regexes to ensure ordering invariance
    TagVector rev_tags;
    const std::string rev_tag_extracted_name = produceTagsReverse(stat_name, rev_tags);

    EXPECT_EQ(expected_tag_extracted_name, rev_tag_extracted_name);
    ASSERT_EQ(expected_tags.size(), rev_tags.size())
        << fmt::format("Stat name '{}' did not produce the expected number of tags when regexes "
                       "were run in reverse order",
                       stat_name);
    EXPECT_TRUE(
        std::is_permutation(expected_tags.begin(), expected_tags.end(), rev_tags.begin(), cmp))
        << fmt::format("Stat name '{}' did not produce the expected tags when regexes were run in "
                       "reverse order",
                       stat_name);
  }

  /**
   * Reimplements TagProducerImpl::produceTags, but extracts the tags in reverse order.
   * This helps demonstrate that the order of extractors does not matter to the end result,
   * assuming we don't care about tag-order. This is in large part correct by design because
   * stat_name is not mutated until all the extraction is done.
   * @param metric_name std::string a name of Stats::Metric (Counter, Gauge, Histogram).
   * @param tags TagVector& a set of Stats::Tag.
   * @return std::string the metric_name with tags removed.
   */
  std::string produceTagsReverse(const std::string& metric_name, TagVector& tags) const {
    // TODO(jmarantz): Skip the creation of string-based tags, creating a StatNameTagVector instead.

    // Note: one discrepancy between this and TagProducerImpl::produceTags is that this
    // version does not add in tag_extractors_.default_tags_ into tags. That doesn't matter
    // for this test, however.
    std::list<const TagExtractor*> extractors; // Note push-front is used to reverse order.
    reinterpret_cast<const TagProducerImpl*>(tag_extractors_.get())
        ->forEachExtractorMatching(metric_name,
                                   [&extractors](const TagExtractorPtr& tag_extractor) {
                                     extractors.push_front(tag_extractor.get());
                                   });

    IntervalSetImpl<size_t> remove_characters;
    TagExtractionContext tag_extraction_context(metric_name);
    for (const TagExtractor* tag_extractor : extractors) {
      tag_extractor->extractTag(tag_extraction_context, tags, remove_characters);
    }
    return StringUtil::removeCharacters(metric_name, remove_characters);
  }

  const Stats::TagVector tags_;
  SymbolTableImpl symbol_table_;
  TagProducerPtr tag_extractors_;
};

TEST(TagExtractorTest, DefaultTagExtractors) {
  const auto& tag_names = Config::TagNames::get();

  // General cluster name
  DefaultTagRegexTester regex_tester;

  // Cluster name
  Tag cluster_tag;
  cluster_tag.name_ = tag_names.CLUSTER_NAME;
  cluster_tag.value_ = "ratelimit";

  regex_tester.testRegex("cluster.ratelimit.upstream_rq_timeout", "cluster.upstream_rq_timeout",
                         {cluster_tag});

  // Health check name
  Tag health_check_tag;
  health_check_tag.name_ = tag_names.HEALTH_CHECK_NAME;
  health_check_tag.value_ = "hc";

  regex_tester.testRegex("cluster.ratelimit.health_check.name.hc.attempt",
                         "cluster.health_check.attempt", {cluster_tag, health_check_tag});

  // Transport socket match name
  Tag transport_socket_match_tag;
  transport_socket_match_tag.name_ = tag_names.TRANSPORT_SOCKET_MATCH;
  transport_socket_match_tag.value_ = "sidecar";

  regex_tester.testRegex("cluster.ratelimit.transport_socket.sidecar.match_total",
                         "cluster.transport_socket.match_total",
                         {cluster_tag, transport_socket_match_tag});

  // Listener SSL
  Tag listener_address;
  listener_address.name_ = tag_names.LISTENER_ADDRESS;

  // ipv6 loopback address
  listener_address.value_ = "[__1]_0";

  // Cipher
  Tag cipher_name;
  cipher_name.name_ = tag_names.SSL_CIPHER;
  cipher_name.value_ = "AES256-SHA";

  regex_tester.testRegex("listener.[__1]_0.ssl.ciphers.AES256-SHA", "listener.ssl.ciphers",
                         {listener_address, cipher_name});

  // Cipher suite
  Tag cipher_suite;
  cipher_suite.name_ = tag_names.SSL_CIPHER_SUITE;
  cipher_suite.value_ = "ECDHE-RSA-AES128-GCM-SHA256";

  regex_tester.testRegex("cluster.ratelimit.ssl.ciphers.ECDHE-RSA-AES128-GCM-SHA256",
                         "cluster.ssl.ciphers", {cluster_tag, cipher_suite});

  // ipv6 non-loopback (for alphabetical chars)
  listener_address.value_ = "[2001_0db8_85a3_0000_0000_8a2e_0370_7334]_3543";
  regex_tester.testRegex(
      "listener.[2001_0db8_85a3_0000_0000_8a2e_0370_7334]_3543.ssl.ciphers.AES256-SHA",
      "listener.ssl.ciphers", {listener_address, cipher_name});

  // ipv4 address
  listener_address.value_ = "127.0.0.1_0";
  regex_tester.testRegex("listener.127.0.0.1_0.ssl.ciphers.AES256-SHA", "listener.ssl.ciphers",
                         {listener_address, cipher_name});

  // Stat prefix listener
  listener_address.value_ = "my_prefix";
  regex_tester.testRegex("listener.my_prefix.ssl.ciphers.AES256-SHA", "listener.ssl.ciphers",
                         {listener_address, cipher_name});

  // Stat prefix with invalid period.
  listener_address.value_ = "prefix";
  regex_tester.testRegex("listener.prefix.notmatching.ssl.ciphers.AES256-SHA",
                         "listener.notmatching.ssl.ciphers", {listener_address, cipher_name});

  // Stat prefix with negative match for `admin`.
  regex_tester.testRegex("listener.admin.ssl.ciphers.AES256-SHA", "listener.admin.ssl.ciphers",
                         {cipher_name});

  // HelloRetryRequests, by curve
  Tag curve_name;
  curve_name.name_ = tag_names.SSL_CURVE;
  curve_name.value_ = "P-384";

  listener_address.value_ = "127.0.0.1_0";
  regex_tester.testRegex("listener.127.0.0.1_0.ssl.hello_retry_requests.P-384",
                         "listener.ssl.hello_retry_requests", {listener_address, curve_name});
  regex_tester.testRegex("cluster.ratelimit.ssl.hello_retry_requests.P-384",
                         "cluster.ssl.hello_retry_requests", {cluster_tag, curve_name});

  // Mongo
  Tag mongo_prefix;
  mongo_prefix.name_ = tag_names.MONGO_PREFIX;
  mongo_prefix.value_ = "mongo_filter";

  Tag mongo_command;
  mongo_command.name_ = tag_names.MONGO_CMD;
  mongo_command.value_ = "foo_cmd";

  Tag mongo_collection;
  mongo_collection.name_ = tag_names.MONGO_COLLECTION;
  mongo_collection.value_ = "bar_collection";

  Tag mongo_callsite;
  mongo_callsite.name_ = tag_names.MONGO_CALLSITE;
  mongo_callsite.value_ = "baz_callsite";

  regex_tester.testRegex("mongo.mongo_filter.op_reply", "mongo.op_reply", {mongo_prefix});
  regex_tester.testRegex("mongo.mongo_filter.cmd.foo_cmd.reply_size", "mongo.cmd.reply_size",
                         {mongo_prefix, mongo_command});
  regex_tester.testRegex("mongo.mongo_filter.collection.bar_collection.query.multi_get",
                         "mongo.collection.query.multi_get", {mongo_prefix, mongo_collection});
  regex_tester.testRegex(
      "mongo.mongo_filter.collection.bar_collection.callsite.baz_callsite.query.scatter_get",
      "mongo.collection.callsite.query.scatter_get",
      {mongo_prefix, mongo_collection, mongo_callsite});

  // Ratelimit
  Tag ratelimit_prefix;
  ratelimit_prefix.name_ = tag_names.RATELIMIT_PREFIX;
  ratelimit_prefix.value_ = "foo_ratelimiter";
  regex_tester.testRegex("ratelimit.foo_ratelimiter.over_limit", "ratelimit.over_limit",
                         {ratelimit_prefix});

  // Local Http Ratelimit
  Tag local_ratelimit_prefix;
  local_ratelimit_prefix.name_ = tag_names.LOCAL_HTTP_RATELIMIT_PREFIX;
  local_ratelimit_prefix.value_ = "foo_ratelimiter";
  regex_tester.testRegex("foo_ratelimiter.http_local_rate_limit.ok", "http_local_rate_limit.ok",
                         {local_ratelimit_prefix});

  // Local network Ratelimit
  local_ratelimit_prefix.name_ = tag_names.LOCAL_NETWORK_RATELIMIT_PREFIX;
  regex_tester.testRegex("local_rate_limit.foo_ratelimiter.rate_limited",
                         "local_rate_limit.rate_limited", {local_ratelimit_prefix});

  // Dynamo
  Tag dynamo_http_prefix;
  dynamo_http_prefix.name_ = tag_names.HTTP_CONN_MANAGER_PREFIX;
  dynamo_http_prefix.value_ = "egress_dynamodb_iad";

  Tag dynamo_operation;
  dynamo_operation.name_ = tag_names.DYNAMO_OPERATION;
  dynamo_operation.value_ = "Query";

  Tag dynamo_table;
  dynamo_table.name_ = tag_names.DYNAMO_TABLE;
  dynamo_table.value_ = "bar_table";

  Tag dynamo_partition;
  dynamo_partition.name_ = tag_names.DYNAMO_PARTITION_ID;
  dynamo_partition.value_ = "ABC1234";

  regex_tester.testRegex("http.egress_dynamodb_iad.downstream_cx_total", "http.downstream_cx_total",
                         {dynamo_http_prefix});
  regex_tester.testRegex("http.egress_dynamodb_iad.dynamodb.operation.Query.upstream_rq_time",
                         "http.dynamodb.operation.upstream_rq_time",
                         {dynamo_http_prefix, dynamo_operation});
  regex_tester.testRegex("http.egress_dynamodb_iad.dynamodb.table.bar_table.upstream_rq_time",
                         "http.dynamodb.table.upstream_rq_time",
                         {dynamo_http_prefix, dynamo_table});
  regex_tester.testRegex(
      "http.egress_dynamodb_iad.dynamodb.table.bar_table.capacity.Query.__partition_id=ABC1234",
      "http.dynamodb.table.capacity",
      {dynamo_http_prefix, dynamo_table, dynamo_operation, dynamo_partition});

  // GRPC Http1.1 Bridge
  Tag grpc_cluster;
  grpc_cluster.name_ = tag_names.CLUSTER_NAME;
  grpc_cluster.value_ = "grpc_cluster";

  Tag grpc_service;
  grpc_service.name_ = tag_names.GRPC_BRIDGE_SERVICE;
  grpc_service.value_ = "grpc_service_1";

  Tag grpc_method;
  grpc_method.name_ = tag_names.GRPC_BRIDGE_METHOD;
  grpc_method.value_ = "grpc_method_1";

  regex_tester.testRegex("cluster.grpc_cluster.grpc.grpc_service_1.grpc_method_1.success",
                         "cluster.grpc.success", {grpc_cluster, grpc_method, grpc_service});

  // Google gRPC client stats: grpc.(<client_prefix>.)<base_stat>
  Tag google_grpc_prefix;
  google_grpc_prefix.name_ = tag_names.GOOGLE_GRPC_CLIENT_PREFIX;
  google_grpc_prefix.value_ = "metrics_service";

  regex_tester.testRegex("grpc.metrics_service.streams_closed_14", "grpc.streams_closed_14",
                         {google_grpc_prefix});

  // Virtual host and cluster
  Tag vhost;
  vhost.name_ = tag_names.VIRTUAL_HOST;
  vhost.value_ = "vhost_1";

  Tag vcluster;
  vcluster.name_ = tag_names.VIRTUAL_CLUSTER;
  vcluster.value_ = "vcluster_1";

  Tag response_code_class;
  response_code_class.name_ = tag_names.RESPONSE_CODE_CLASS;
  response_code_class.value_ = "2";

  Tag response_code;
  response_code.name_ = tag_names.RESPONSE_CODE;
  response_code.value_ = "200";

  regex_tester.testRegex("vhost.vhost_1.vcluster.vcluster_1.upstream_rq_2xx",
                         "vhost.vcluster.upstream_rq_xx", {vhost, vcluster, response_code_class});
  regex_tester.testRegex("vhost.vhost_1.vcluster.vcluster_1.upstream_rq_200",
                         "vhost.vcluster.upstream_rq", {vhost, vcluster, response_code});

  // Listener http prefix
  Tag listener_http_prefix;
  listener_http_prefix.name_ = tag_names.HTTP_CONN_MANAGER_PREFIX;
  listener_http_prefix.value_ = "http_prefix";

  listener_address.value_ = "127.0.0.1_3012";
  response_code_class.value_ = "5";

  regex_tester.testRegex("listener.127.0.0.1_3012.http.http_prefix.downstream_rq_5xx",
                         "listener.http.downstream_rq_xx",
                         {listener_http_prefix, listener_address, response_code_class});

  // User agent
  Tag user_agent;
  user_agent.name_ = tag_names.HTTP_USER_AGENT;
  user_agent.value_ = "ios";

  regex_tester.testRegex("http.egress_dynamodb_iad.user_agent.ios.downstream_cx_total",
                         "http.user_agent.downstream_cx_total", {user_agent, dynamo_http_prefix});

  // Client SSL Prefix
  Tag client_ssl;
  client_ssl.name_ = tag_names.CLIENTSSL_PREFIX;
  client_ssl.value_ = "clientssl_prefix";

  regex_tester.testRegex("auth.clientssl.clientssl_prefix.auth_ip_allowlist",
                         "auth.clientssl.auth_ip_allowlist", {client_ssl});

  // TCP Prefix
  Tag tcp_prefix;
  tcp_prefix.name_ = tag_names.TCP_PREFIX;
  tcp_prefix.value_ = "tcp_prefix";

  regex_tester.testRegex("tcp.tcp_prefix.downstream_flow_control_resumed_reading_total",
                         "tcp.downstream_flow_control_resumed_reading_total", {tcp_prefix});

  // UDP Prefix
  Tag udp_prefix;
  udp_prefix.name_ = tag_names.UDP_PREFIX;
  udp_prefix.value_ = "udp_prefix";

  regex_tester.testRegex("udp.udp_prefix.downstream_flow_control_resumed_reading_total",
                         "udp.downstream_flow_control_resumed_reading_total", {udp_prefix});

  // Fault Downstream Cluster
  Tag fault_connection_manager;
  fault_connection_manager.name_ = tag_names.HTTP_CONN_MANAGER_PREFIX;
  fault_connection_manager.value_ = "fault_connection_manager";

  Tag fault_downstream_cluster;
  fault_downstream_cluster.name_ = tag_names.FAULT_DOWNSTREAM_CLUSTER;
  fault_downstream_cluster.value_ = "fault_cluster";

  regex_tester.testRegex("http.fault_connection_manager.fault.fault_cluster.aborts_injected",
                         "http.fault.aborts_injected",
                         {fault_connection_manager, fault_downstream_cluster});

  // HTTP Connection Manager and Route
  Tag rds_hcm;
  rds_hcm.name_ = tag_names.HTTP_CONN_MANAGER_PREFIX;
  rds_hcm.value_ = "rds_connection_manager";

  Tag rds_route_config;
  rds_route_config.name_ = tag_names.RDS_ROUTE_CONFIG;
  rds_route_config.value_ = "agg/route_config.1-23";

  regex_tester.testRegex("http.rds_connection_manager.rds.agg/route_config.1-23.update_success",
                         "http.rds.update_success", {rds_hcm, rds_route_config});

  // SRDS.
  Tag scoped_rds_hcm;

  scoped_rds_hcm.name_ = tag_names.HTTP_CONN_MANAGER_PREFIX;
  scoped_rds_hcm.value_ = "scoped_rds_connection_manager";

  Tag scoped_rds_route_config;
  scoped_rds_route_config.name_ = tag_names.SCOPED_RDS_CONFIG;
  scoped_rds_route_config.value_ = "scoped_route_config.123";

  regex_tester.testRegex(
      "http.scoped_rds_connection_manager.scoped_rds.scoped_route_config.123.update_success",
      "http.scoped_rds.update_success", {scoped_rds_hcm, scoped_rds_route_config});

  // Listener manager worker id
  Tag worker_id;
  worker_id.name_ = tag_names.WORKER_ID;
  worker_id.value_ = "123";

  regex_tester.testRegex("listener_manager.worker_123.dispatcher.loop_duration_us",
                         "listener_manager.worker.dispatcher.loop_duration_us", {worker_id});

  // Listener worker id
  listener_address.value_ = "127.0.0.1_3012";
  regex_tester.testRegex("listener.127.0.0.1_3012.worker_123.downstream_cx_active",
                         "listener.worker.downstream_cx_active", {listener_address, worker_id});

  listener_address.value_ = "myprefix";
  regex_tester.testRegex("listener.myprefix.worker_123.downstream_cx_active",
                         "listener.worker.downstream_cx_active", {listener_address, worker_id});

  // Server worker id
  regex_tester.testRegex("server.worker_123.watchdog_miss", "server.worker.watchdog_miss",
                         {worker_id});

  // Thrift Proxy Prefix
  Tag thrift_prefix;
  thrift_prefix.name_ = tag_names.THRIFT_PREFIX;
  thrift_prefix.value_ = "thrift_prefix";
  regex_tester.testRegex("thrift.thrift_prefix.response", "thrift.response", {thrift_prefix});

  // Redis Proxy Prefix
  Tag redis_prefix;
  redis_prefix.name_ = tag_names.REDIS_PREFIX;
  redis_prefix.value_ = "my_redis_prefix";
  regex_tester.testRegex("redis.my_redis_prefix.response", "redis.response", {redis_prefix});

  // Dns Filter Prefix
  Tag dns_filter_prefix;
  dns_filter_prefix.name_ = tag_names.DNS_FILTER_PREFIX;
  dns_filter_prefix.value_ = "my_dns_prefix";
  regex_tester.testRegex("dns_filter.my_dns_prefix.local_a_record_answers",
                         "dns_filter.local_a_record_answers", {dns_filter_prefix});

  // Connection Limit Filter Prefix
  Tag connection_limit_prefix;
  connection_limit_prefix.name_ = tag_names.CONNECTION_LIMIT_PREFIX;
  connection_limit_prefix.value_ = "my_connection_limit_prefix";
  regex_tester.testRegex("connection_limit.my_connection_limit_prefix.limited_connections",
                         "connection_limit.limited_connections", {connection_limit_prefix});

  // Request Mirror Policy Prefix
  Tag mirror_prefix;
  mirror_prefix.name_ = tag_names.MIRROR_PREFIX;
  mirror_prefix.value_ = "my_mirror_prefix";
  regex_tester.testRegex("mirror.my_mirror_prefix.rq_started", "mirror.rq_started",
                         {mirror_prefix});

  // Request Mirror Policy Prefix containing dots
  Tag dotted_mirror_prefix;
  dotted_mirror_prefix.name_ = tag_names.MIRROR_PREFIX;
  dotted_mirror_prefix.value_ = "my.mirror.prefix";
  regex_tester.testRegex("mirror.my.mirror.prefix.rq_no_cluster", "mirror.rq_no_cluster",
                         {dotted_mirror_prefix});

  // RBAC Filter Prefix
  Tag rbac_prefix;
  rbac_prefix.name_ = tag_names.RBAC_PREFIX;
  rbac_prefix.value_ = "my_rbac_prefix";
  regex_tester.testRegex("my_rbac_prefix.rbac.allowed", "rbac.allowed", {rbac_prefix});

  // RBAC HTTP Filter Prefix
  Tag rbac_http_hcm_prefix;
  rbac_http_hcm_prefix.name_ = tag_names.HTTP_CONN_MANAGER_PREFIX;
  rbac_http_hcm_prefix.value_ = "hcm_prefix";

  Tag rbac_http_prefix;
  rbac_http_prefix.name_ = tag_names.RBAC_HTTP_PREFIX;
  rbac_http_prefix.value_ = "prefix";
  regex_tester.testRegex("http.hcm_prefix.rbac.prefix.allowed", "http.rbac.allowed",
                         {rbac_http_hcm_prefix, rbac_http_prefix});

  // RBAC HTTP Filter Per-Policy Prefix
  Tag rbac_policy_name;
  rbac_policy_name.name_ = tag_names.RBAC_POLICY_NAME;
  rbac_policy_name.value_ = "my_rbac_policy";
  regex_tester.testRegex("http.hcm_prefix.rbac.policy.my_rbac_policy.allowed",
                         "http.rbac.policy.allowed", {rbac_http_hcm_prefix, rbac_policy_name});
  regex_tester.testRegex("http.hcm_prefix.rbac.policy.my_rbac_policy.denied",
                         "http.rbac.policy.denied", {rbac_http_hcm_prefix, rbac_policy_name});
  regex_tester.testRegex("http.hcm_prefix.rbac.prefix.policy.my_rbac_"
                         "policy.shadow_allowed",
                         "http.rbac.policy.shadow_allowed",
                         {rbac_http_hcm_prefix, rbac_http_prefix, rbac_policy_name});
  regex_tester.testRegex("http.hcm_prefix.rbac.prefix.policy.my_rbac_policy.shadow_denied",
                         "http.rbac.policy.shadow_denied",
                         {rbac_http_hcm_prefix, rbac_http_prefix, rbac_policy_name});

  // RBAC Network Filter Rules Prefix and Per-Policy Prefix
  Tag rbac_rules_prefix;
  rbac_rules_prefix.name_ = tag_names.RBAC_RULES_PREFIX;
  rbac_rules_prefix.value_ = "shadow_prefix";
  regex_tester.testRegex("my_rbac_prefix.rbac.shadow_prefix.shadow_allowed", "rbac.shadow_allowed",
                         {rbac_prefix, rbac_rules_prefix});
  regex_tester.testRegex("my_rbac_prefix.rbac.policy.my_rbac_policy.denied", "rbac.policy.denied",
                         {rbac_prefix, rbac_policy_name});
  regex_tester.testRegex("my_rbac_prefix.rbac.shadow_prefix.policy.my_rbac_policy.shadow_denied",
                         "rbac.policy.shadow_denied",
                         {rbac_prefix, rbac_rules_prefix, rbac_policy_name});

  // RBAC Upstream HTTP Filter Per-Policy Prefix
  Tag rbac_cluster_name;
  rbac_cluster_name.name_ = tag_names.CLUSTER_NAME;
  rbac_cluster_name.value_ = "fake_cluster";
  regex_tester.testRegex("cluster.fake_cluster.rbac.policy.my_rbac_policy.denied",
                         "cluster.rbac.policy.denied", {rbac_cluster_name, rbac_policy_name});
  regex_tester.testRegex("cluster.fake_cluster.rbac.prefix.policy.my_rbac_policy.shadow_denied",
                         "cluster.rbac.prefix.policy.shadow_denied",
                         {rbac_cluster_name, rbac_policy_name});

  // Proxy Protocol stat prefix
  Tag proxy_protocol_prefix;
  proxy_protocol_prefix.name_ = tag_names.PROXY_PROTOCOL_PREFIX;
  proxy_protocol_prefix.value_ = "test_stat_prefix";
  regex_tester.testRegex("proxy_proto.not_found_disallowed", "proxy_proto.not_found_disallowed",
                         {});
  regex_tester.testRegex("proxy_proto.test_stat_prefix.not_found_disallowed",
                         "proxy_proto.not_found_disallowed", {proxy_protocol_prefix});

  // Proxy Protocol version prefix
  Tag proxy_protocol_version;
  proxy_protocol_version.name_ = tag_names.PROXY_PROTOCOL_VERSION;
  proxy_protocol_version.value_ = "2";
  regex_tester.testRegex("proxy_proto.versions.v2.error", "proxy_proto.error",
                         {proxy_protocol_version});
  regex_tester.testRegex("proxy_proto.test_stat_prefix.versions.v2.error", "proxy_proto.error",
                         {proxy_protocol_prefix, proxy_protocol_version});

  // TLS certificates
  Tag certificate_name;
  certificate_name.name_ = tag_names.TLS_CERTIFICATE;
  certificate_name.value_ = "server_cert";

  // Listener test
  listener_address.value_ = "0.0.0.0_0";
  regex_tester.testRegex(
      "listener.0.0.0.0_0.ssl.certificate.server_cert.expiration_unix_time_seconds",
      "listener.ssl.certificate.expiration_unix_time_seconds",
      {listener_address, certificate_name});

  // Cluster test
  Tag test_cluster;
  test_cluster.name_ = tag_names.CLUSTER_NAME;
  test_cluster.value_ = "test_cluster";
  regex_tester.testRegex(
      "cluster.test_cluster.ssl.certificate.server_cert.expiration_unix_time_seconds",
      "cluster.ssl.certificate.expiration_unix_time_seconds", {test_cluster, certificate_name});

  // resource name test
  Tag sds_resource;
  sds_resource.name_ = tag_names.XDS_RESOURCE_NAME;
  sds_resource.value_ = "xds_trusted_ca";
  regex_tester.testRegex("sds.xds_trusted_ca.update_attempt", "sds.update_attempt", {sds_resource});

  // Upstream per-zone stats
  Tag from_zone;
  from_zone.name_ = tag_names.UPSTREAM_FROM_ZONE;
  from_zone.value_ = "zone_a";
  Tag to_zone;
  to_zone.name_ = tag_names.UPSTREAM_TO_ZONE;
  to_zone.value_ = "zone_b";
  regex_tester.testRegex("cluster.test_cluster.zone.zone_a.zone_b.upstream_rq_200",
                         "cluster.zone.upstream_rq",
                         {test_cluster, from_zone, to_zone, response_code});
  regex_tester.testRegex("cluster.test_cluster.alt_prefix.zone.zone_a.zone_b.upstream_rq_time",
                         "cluster.alt_prefix.zone.upstream_rq_time",
                         {test_cluster, from_zone, to_zone});
  regex_tester.testRegex("cluster.test_cluster.zone.zone_a.zone_b.thrift.upstream_resp_success",
                         "cluster.zone.thrift.upstream_resp_success",
                         {test_cluster, from_zone, to_zone});
}

TEST(TagExtractorTest, ExtAuthzTagExtractors) {
  const auto& tag_names = Config::TagNames::get();

  Tag listener_http_prefix;
  listener_http_prefix.name_ = tag_names.HTTP_CONN_MANAGER_PREFIX;
  listener_http_prefix.value_ = "http_prefix";

  Tag grpc_cluster;
  grpc_cluster.name_ = tag_names.CLUSTER_NAME;
  grpc_cluster.value_ = "grpc_cluster";

  DefaultTagRegexTester regex_tester;

  // ExtAuthz Prefix
  Tag ext_authz_prefix;
  ext_authz_prefix.name_ = tag_names.EXT_AUTHZ_PREFIX;
  ext_authz_prefix.value_ = "authpfx";
  regex_tester.testRegex("http.http_prefix.ext_authz.authpfx.denied", "http.ext_authz.denied",
                         {listener_http_prefix, ext_authz_prefix});
  regex_tester.testRegex("cluster.grpc_cluster.ext_authz.authpfx.ok", "cluster.ext_authz.ok",
                         {grpc_cluster, ext_authz_prefix});
}

TEST(TagExtractorTest, GoogleGrpcClientPrefixTagExtractors) {
  DefaultTagRegexTester tester;
  const auto& names = Config::TagNames::get();
  const Tag client{names.GOOGLE_GRPC_CLIENT_PREFIX, "control.example"};
  const Tag secret{names.XDS_RESOURCE_NAME, "cert"};

  tester.testRegex("grpc.accesslog.streams_closed_14", "grpc.streams_closed_14",
                   {{names.GOOGLE_GRPC_CLIENT_PREFIX, "accesslog"}});
  tester.testRegex("listener_manager.lds.grpc.control.example.streams_total",
                   "listener_manager.lds.grpc.streams_total", {client});
  tester.testRegex("sds.cert.grpc.control.example.streams_closed_12", "sds.grpc.streams_closed_12",
                   {secret, client});
  tester.testRegex(
      "extension_config_discovery.http_filter.payments.v1.grpc.control.example.streams_total",
      "extension_config_discovery.http_filter.payments.v1.grpc.streams_total", {client});

  tester.testRegex("listener_manager.lds.grpc.control.example.google_grpc_client_creation",
                   "listener_manager.lds.grpc.google_grpc_client_creation", {client});

  // A resource can contain ".grpc." even when the metric is unrelated to the gRPC client.
  tester.testRegex("sds.cert.grpc.prod.key_rotation_failed", "sds.grpc.prod.key_rotation_failed",
                   {secret});
  tester.testRegex("extension_config_discovery.http_filter.payments.grpc.prod.config_reload",
                   "extension_config_discovery.http_filter.payments.grpc.prod.config_reload", {});
  tester.testRegex("listener_manager.lds.grpc.control.example.streams_closed_invalid",
                   "listener_manager.lds.grpc.control.example.streams_closed_invalid", {});

  // The flat name cannot distinguish resource "cert" / client "prod.grpc.control" from
  // resource "cert.grpc.prod" / client "control".
  tester.testRegex("sds.cert.grpc.prod.grpc.control.streams_total",
                   "sds.grpc.prod.grpc.control.streams_total", {secret});
  tester.testRegex(
      "extension_config_discovery.http_filter.payments.grpc.grpc.control.streams_closed_0",
      "extension_config_discovery.http_filter.payments.grpc.grpc.control.streams_closed_0", {});
}

TEST(TagExtractorTest, FcdsTagExtractors) {
  DefaultTagRegexTester tester;
  const auto& names = Config::TagNames::get();

  // FCDS filter chain HTTP listener stats with simple and dotted/xdstp names.
  const Tag simple_chain{names.FILTER_CHAIN_NAME, "dynamic_filter_chain_1"};
  const Tag dotted_chain{names.FILTER_CHAIN_NAME,
                         "xdstp://authority/envoy.config.listener.v3.FilterChain/svc.ns"};
  const Tag hcm_prefix{names.HTTP_CONN_MANAGER_PREFIX, "fcds_test"};
  const Tag response_code_class{names.RESPONSE_CODE_CLASS, "2"};
  const Tag response_code{names.RESPONSE_CODE, "200"};

  tester.testRegex("filter_chain.dynamic_filter_chain_1.http.fcds_test.downstream_rq_2xx",
                   "filter_chain.http.downstream_rq_xx",
                   {simple_chain, hcm_prefix, response_code_class});
  tester.testRegex(
      "filter_chain.xdstp://authority/envoy.config.listener.v3.FilterChain/svc.ns.http.fcds_test."
      "downstream_rq_200",
      "filter_chain.http.downstream_rq", {dotted_chain, hcm_prefix, response_code});
}

TEST(TagExtractorTest, ExtractRegexPrefix) {
  TagExtractorPtr tag_extractor; // Keep tag_extractor in this scope to prolong prefix lifetime.
  auto extractRegexPrefix = [&tag_extractor](const std::string& regex) -> absl::string_view {
    tag_extractor = TagExtractorStdRegexImpl::createTagExtractor("foo", regex).value();
    return tag_extractor->prefixToken();
  };

  EXPECT_EQ("", extractRegexPrefix("^prefix(foo)."));
  EXPECT_EQ("prefix", extractRegexPrefix("^prefix\\.foo"));
  EXPECT_EQ("prefix_optional", extractRegexPrefix("^prefix_optional(?=\\.)"));
  EXPECT_EQ("", extractRegexPrefix("^notACompleteToken"));   //
  EXPECT_EQ("onlyToken", extractRegexPrefix("^onlyToken$")); //
  EXPECT_EQ("", extractRegexPrefix("(prefix)"));
  EXPECT_EQ("", extractRegexPrefix("^(prefix)"));
  EXPECT_EQ("", extractRegexPrefix("prefix(foo)"));
}

TEST(TagExtractorTest, CreateTagExtractorNoRegex) {
  EXPECT_THAT(
      TagExtractorStdRegexImpl::createTagExtractor("no such default tag", "").status().message(),
      testing::ContainsRegex("^No regex specified for tag specifier and no default"));
}

class TagExtractorTokensTest : public testing::Test {
protected:
  bool extract(absl::string_view tag_name, absl::string_view pattern, absl::string_view stat_name) {
    TagExtractorTokensImpl tokens(tag_name, pattern);
    IntervalSetImpl<size_t> remove_characters;
    tags_.clear();
    TagExtractionContext tag_extraction_context(stat_name);
    bool extracted = tokens.extractTag(tag_extraction_context, tags_, remove_characters);
    if (extracted) {
      tag_extracted_name_ = StringUtil::removeCharacters(stat_name, remove_characters);
    } else {
      tag_extracted_name_.clear();
    }
    return extracted;
  }

  std::vector<Tag> tags_;
  std::string tag_extracted_name_;
};

TEST_F(TagExtractorTokensTest, Prefix) {
  EXPECT_EQ("prefix", TagExtractorTokensImpl("name", "prefix.foo.$").prefixToken());
  EXPECT_EQ("prefix", TagExtractorTokensImpl("name", "prefix.$.*").prefixToken());
  EXPECT_EQ("", TagExtractorTokensImpl("name", "*.foo.$").prefixToken());
  EXPECT_EQ("", TagExtractorTokensImpl("name", "**.foo.$").prefixToken());
  EXPECT_EQ("", TagExtractorTokensImpl("name", "$.foo.$").prefixToken());
  EXPECT_EQ("", TagExtractorTokensImpl("name", "*.$").prefixToken());
  EXPECT_EQ("", TagExtractorTokensImpl("name", "**.$").prefixToken());
  EXPECT_EQ("", TagExtractorTokensImpl("name", "$").prefixToken());
}

TEST_F(TagExtractorTokensTest, TokensMatchStart) {
  EXPECT_TRUE(extract("when", "$.is.the.time", "now.is.the.time"));
  EXPECT_THAT(tags_, ElementsAre(Tag{"when", "now"}));
  EXPECT_EQ("is.the.time", tag_extracted_name_);
}

TEST_F(TagExtractorTokensTest, TokensMatchStartWild) {
  EXPECT_TRUE(extract("when", "$.is.the.*", "now.is.the.time"));
  EXPECT_THAT(tags_, ElementsAre(Tag{"when", "now"}));
  EXPECT_EQ("is.the.time", tag_extracted_name_);
}

TEST_F(TagExtractorTokensTest, TokensMatchStartDoubleWildLong) {
  EXPECT_TRUE(extract("when", "$.is.the.**", "now.is.the.time.to.come.to.the.aid"));
  EXPECT_THAT(tags_, ElementsAre(Tag{"when", "now"}));
  EXPECT_EQ("is.the.time.to.come.to.the.aid", tag_extracted_name_);
}

TEST_F(TagExtractorTokensTest, TokensMatchStartSingleWildLong) {
  EXPECT_FALSE(extract("when", "$.is.the.*", "now.is.the.time.to.come.to.the.aid"));
}

TEST_F(TagExtractorTokensTest, TokensMatchStartDoubleWild) {
  EXPECT_TRUE(extract("when", "$.**.aid", "now.is.the.time.to.come.to.the.aid"));
  EXPECT_THAT(tags_, ElementsAre(Tag{"when", "now"}));
  EXPECT_EQ("is.the.time.to.come.to.the.aid", tag_extracted_name_);
}

TEST_F(TagExtractorTokensTest, TokensMatchStartDoubleWildBacktrackEarlyMatch) {
  EXPECT_TRUE(extract("when", "$.**.aid.of.their",
                      "now.is.the.time.to.come.to.the.aid.backtrack.now.aid.of.their"));
  EXPECT_THAT(tags_, ElementsAre(Tag{"when", "now"}));
  EXPECT_EQ("is.the.time.to.come.to.the.aid.backtrack.now.aid.of.their", tag_extracted_name_);
}

TEST_F(TagExtractorTokensTest, TokensMatchStartDoubleWildBacktrackImmediateMatchMiddle) {
  EXPECT_TRUE(extract("match", "now.**.$.of.their",
                      "now.is.the.time.to.come.to.the.aid.fake.aid.real.of.their"));
  EXPECT_THAT(tags_, ElementsAre(Tag{"match", "real"}));
  EXPECT_EQ("now.is.the.time.to.come.to.the.aid.fake.aid.of.their", tag_extracted_name_);
}

TEST_F(TagExtractorTokensTest, TokensMatchStartDoubleWildBacktrackLateMatchMiddle) {
  EXPECT_TRUE(extract("match", "now.**.aid.$.of.their",
                      "now.is.the.time.to.come.to.the.aid.fake.aid.real.of.their"));
  EXPECT_THAT(tags_, ElementsAre(Tag{"match", "real"}));
  EXPECT_EQ("now.is.the.time.to.come.to.the.aid.fake.aid.of.their", tag_extracted_name_);
}

TEST_F(TagExtractorTokensTest, TokensMatchMiddle) {
  EXPECT_TRUE(extract("article", "now.is.$.time", "now.is.the.time"));
  EXPECT_THAT(tags_, ElementsAre(Tag{"article", "the"}));
  EXPECT_EQ("now.is.time", tag_extracted_name_);
}

TEST_F(TagExtractorTokensTest, TokensMatchMiddleWild) {
  EXPECT_TRUE(extract("article", "now.*.$.time", "now.is.the.time"));
  EXPECT_THAT(tags_, ElementsAre(Tag{"article", "the"}));
  EXPECT_EQ("now.is.time", tag_extracted_name_);
}

TEST_F(TagExtractorTokensTest, TokensMatchEnd) {
  EXPECT_TRUE(extract("what", "now.is.the.$", "now.is.the.time"));
  EXPECT_THAT(tags_, ElementsAre(Tag{"what", "time"}));
  EXPECT_EQ("now.is.the", tag_extracted_name_);
}

TEST_F(TagExtractorTokensTest, TokensMismatchString) {
  EXPECT_FALSE(extract("article", "now.is.$.time", "now.was.the.time"));
}

TEST_F(TagExtractorTokensTest, TokensMismatchNameTooLong) {
  EXPECT_FALSE(extract("article", "now.$.the", "now.is.the.time"));
}

TEST_F(TagExtractorTokensTest, TokensMismatchPatternTooLong) {
  EXPECT_FALSE(extract("article", "now.$.the.time.to", "now.is.the.time"));
}

} // namespace Stats
} // namespace Envoy
