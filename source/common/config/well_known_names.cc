#include "source/common/config/well_known_names.h"

#include "absl/strings/str_replace.h"

namespace Envoy {
namespace Config {

namespace {

const absl::string_view TAG_VALUE_REGEX = R"([^\.]+)";

// Counters created by Grpc::GoogleAsyncClientImpl in the client scope.
constexpr absl::string_view GOOGLE_GRPC_STAT_REGEX =
    R"((?:google_grpc_client_creation|streams_(?:total|closed_[0-9]+)))";

// To allow for more readable regular expressions to be declared below, and to
// reduce duplication, define a few common pattern substitutions for regex
// segments.
std::string expandRegex(const std::string& regex) {
  return absl::StrReplaceAll(
      regex, {// Regex to look for either IPv4 or IPv6 addresses plus port number after underscore.
              {"<ADDRESS>", R"((?:(?:\d{1,3}\.\d{1,3}\.\d{1,3}\.\d{1,3}|\[[a-fA-F_\d]+\])_\d+))"},
              // Cipher names can contain alphanumerics with dashes and
              // underscores.
              {"<CIPHER>", R"([\w-]+)"},
              // TLS version strings are always of the form "TLSv1.3".
              {"<TLS_VERSION>", R"(TLSv\d\.\d)"},
              // A generic name can contain any character except dots.
              {"<TAG_VALUE>", TAG_VALUE_REGEX},
              {"<GOOGLE_GRPC_STAT>", GOOGLE_GRPC_STAT_REGEX},
              // Both the resource and client names may contain ".grpc.". If a second delimiter
              // could also introduce a client, the first alternative leaves the capture empty.
              {"<RESOURCE_GRPC_CLIENT>", R"(.+?\.grpc\.(?:(?:.*\.)?grpc\..+\.|((.+)\.)))"},
              // Route names may contain dots and slashes in addition to
              // alphanumerics, underscores, and dashes.
              {"<ROUTE_CONFIG_NAME>", R"([\w-\./]+)"},
              // Scoped Route names are named similarly to route config names.
              {"<SCOPED_ROUTE_CONFIG_NAME>", R"([\w-\.]+)"},
              // Match a prefix that is either a listener plus name or cluster plus name
              {"<LISTENER_OR_CLUSTER_WITH_NAME>", R"((?:listener|cluster)\..*?)"},
              {"<PROXY_PROTOCOL_VERSION>", R"(\d)"}});
}

const Regex::CompiledGoogleReMatcher& validTagValueRegex() {
  CONSTRUCT_ON_FIRST_USE(Regex::CompiledGoogleReMatcherNoSafetyChecks,
                         absl::StrCat("^", TAG_VALUE_REGEX, "$"));
}

} // namespace

bool doesTagNameValueMatchInvalidCharRegex(absl::string_view name) {
  return validTagValueRegex().match(name);
}

TagNameValues::TagNameValues() {
  // Note: the default regexes are defined below in the order that they will typically be matched
  // (see the TagExtractor class definition for an explanation of the iterative matching process).
  // This ordering is roughly from most specific to least specific. Despite the fact that these
  // regexes are defined with a particular ordering in mind, users can customize the ordering of the
  // processing of the default tag extraction regexes and include custom tags with regexes via the
  // bootstrap configuration. Because of this flexibility, these regexes are designed to not
  // interfere with one another no matter the ordering. They are tested in forward and reverse
  // ordering to ensure they will be safe in most ordering configurations.

  // To give a more user-friendly explanation of the intended behavior of each regex, each is
  // preceded by a comment with a simplified notation to explain what the regex is designed to
  // match:
  // - The text that the regex is intended to capture will be enclosed in ().
  // - Other default tags that are expected to exist in the name (and may or may not have been
  // removed before this regex has been applied) are enclosed in [].
  // - Stand-ins for a variable segment of the name (including inside capture groups) will be
  // enclosed in <>.
  // - Typical * notation will be used to denote an arbitrary set of characters.

  // *_rq(_<response_code>)
  addRe2(RESPONSE_CODE, R"(_rq(_(\d{3}))$)", "_rq_");

  // *_rq_(<response_code_class>)xx
  addRe2(RESPONSE_CODE_CLASS, R"(_rq_((\d))xx$)", "_rq_");

  // http.[<stat_prefix>.]dynamodb.table.[<table_name>.]capacity.[<operation_name>.](__partition_id=<last_seven_characters_from_partition_id>)
  addRe2(
      DYNAMO_PARTITION_ID,
      R"(^http\.<TAG_VALUE>\.dynamodb\.table\.<TAG_VALUE>\.capacity\.<TAG_VALUE>(\.__partition_id=(\w{7}))$)",
      ".dynamodb.table.");

  // http.[<stat_prefix>.]dynamodb.operation.(<operation_name>.)* or
  // http.[<stat_prefix>.]dynamodb.table.[<table_name>.]capacity.(<operation_name>.)[<partition_id>]
  addRe2(
      DYNAMO_OPERATION,
      R"(^http\.<TAG_VALUE>\.dynamodb.(?:operation|table\.<TAG_VALUE>\.capacity)(\.(<TAG_VALUE>))(?:\.|$))",
      ".dynamodb.");

  // mongo.[<stat_prefix>.]collection.[<collection>.]callsite.(<callsite>.)query.*
  addTokenized(MONGO_CALLSITE, "mongo.*.collection.*.callsite.$.query.**");

  // http.[<stat_prefix>.]dynamodb.table.(<table_name>.)* or
  // http.[<stat_prefix>.]dynamodb.error.(<table_name>.)*
  addRe2(DYNAMO_TABLE, R"(^http\.<TAG_VALUE>\.dynamodb.(?:table|error)\.((<TAG_VALUE>)\.))",
         ".dynamodb.");

  // mongo.[<stat_prefix>.]collection.(<collection>.)query.*
  addTokenized(MONGO_COLLECTION, "mongo.*.collection.$.**.query.*");

  // mongo.[<stat_prefix>.]cmd.(<cmd>.)*
  addTokenized(MONGO_CMD, "mongo.*.cmd.$.**");

  // cluster.[<route_target_cluster>.]grpc.[<grpc_service>.](<grpc_method>.)*
  addTokenized(GRPC_BRIDGE_METHOD, "cluster.*.grpc.*.$.**");

  // http.[<stat_prefix>.]user_agent.(<user_agent>.)*
  addTokenized(HTTP_USER_AGENT, "http.*.user_agent.$.**");

  // vhost.[<virtual host name>.]vcluster.(<virtual_cluster_name>.)*
  addTokenized(VIRTUAL_CLUSTER, "vhost.*.vcluster.$.**");

  // http.[<stat_prefix>.]fault.(<downstream_cluster>.)*
  addTokenized(FAULT_DOWNSTREAM_CLUSTER, "http.*.fault.$.**");

  // listener.[<address>.]ssl.ciphers.(<cipher>)
  addRe2(SSL_CIPHER, R"(^listener\..*?\.ssl\.ciphers(\.(<CIPHER>))$)", ".ssl.ciphers.");

  // Curves and ciphers have the same pattern so they use the same regex.
  // listener.[<address>.]ssl.curves.(<curve>)
  addRe2(SSL_CURVE, R"(^<LISTENER_OR_CLUSTER_WITH_NAME>\.ssl\.curves(\.(<CIPHER>))$)",
         ".ssl.curves.");

  // listener.[<address>.]ssl.hello_retry_requests.(<curve>)
  addRe2(SSL_CURVE, R"(^<LISTENER_OR_CLUSTER_WITH_NAME>\.ssl\.hello_retry_requests(\.(<CIPHER>))$)",
         ".ssl.hello_retry_requests.");

  // Signing algorithms and ciphers have the same pattern so they use the same regex.
  // listener.[<address>.]ssl.sigalgs.(<algorithm>)
  addRe2(SSL_SIGALG, R"(^<LISTENER_OR_CLUSTER_WITH_NAME>\.ssl\.sigalgs(\.(<CIPHER>))$)",
         ".ssl.sigalgs.");

  // listener.[<address>.]ssl.local_sigalgs.(<algorithm>)
  addRe2(SSL_SIGALG, R"(^<LISTENER_OR_CLUSTER_WITH_NAME>\.ssl\.local_sigalgs(\.(<CIPHER>))$)",
         ".ssl.local_sigalgs.");

  // listener.[<address>.]ssl.versions.(<version>)
  addRe2(SSL_VERSION, R"(^<LISTENER_OR_CLUSTER_WITH_NAME>\.ssl\.versions(\.(<TLS_VERSION>))$)",
         ".ssl.versions.");

  // cluster.[<cluster_name>.]ssl.ciphers.(<cipher>)
  addRe2(SSL_CIPHER_SUITE, R"(^cluster\.<TAG_VALUE>\.ssl\.ciphers(\.(<CIPHER>))$)",
         ".ssl.ciphers.");

  // cluster.[<route_target_cluster>.]grpc.(<grpc_service>.)*
  addTokenized(GRPC_BRIDGE_SERVICE, "cluster.*.grpc.$.**");

  // tcp.(<stat_prefix>.)*
  addTokenized(TCP_PREFIX, "tcp.$.**");

  // udp.(<stat_prefix>.)*
  addTokenized(UDP_PREFIX, "udp.$.**");

  // auth.clientssl.(<stat_prefix>.)*
  addTokenized(CLIENTSSL_PREFIX, "auth.clientssl.$.**");

  // ratelimit.(<stat_prefix>.)*
  addTokenized(RATELIMIT_PREFIX, "ratelimit.$.**");

  // cluster.(<cluster_name>.)*
  addTokenized(CLUSTER_NAME, "cluster.$.**");

  // cluster.<cluster_name>.health_check.name.(<health_check_name>.)*
  addRe2(HEALTH_CHECK_NAME, R"(^cluster\.<TAG_VALUE>\.health_check(\.name\.(<TAG_VALUE>))\..+)",
         ".health_check.");

  // cluster.[<cluster_name>.]transport_socket.(<transport_socket_match>.)match_total
  addTokenized(TRANSPORT_SOCKET_MATCH, "cluster.*.transport_socket.$.match_total");

  // cluster.[<cluster_name>.[<alt_prefix>.]]zone.(<from_zone>.)<to_zone>.*
  addTokenized(UPSTREAM_FROM_ZONE, "cluster.**.zone.$.*.**");

  // cluster.[<cluster_name>.[<alt_prefix>.]]zone.[<from_zone>.](<to_zone>.)*
  addTokenized(UPSTREAM_TO_ZONE, "cluster.**.zone.*.$.**");

  // listener.[<address>.]http.(<stat_prefix>.)*
  // The <address> part can be anything here (.*?) for the sake of a simpler
  // internal state of the regex which performs better.
  addRe2(HTTP_CONN_MANAGER_PREFIX, R"(^listener\..*?\.http\.((<TAG_VALUE>)\.))", ".http.");

  // Extract ext_authz stat_prefix field
  // cluster.[<cluster>.]ext_authz.[<ext_authz_prefix>.]*
  addTokenized(EXT_AUTHZ_PREFIX, "cluster.*.ext_authz.$.**");
  // http.[<http_conn_mgr_prefix>.]ext_authz.[<ext_authz_prefix>.]*
  addTokenized(EXT_AUTHZ_PREFIX, "http.*.ext_authz.$.**");

  // http.(<stat_prefix>.)*
  addTokenized(HTTP_CONN_MANAGER_PREFIX, "http.$.**");

  // listener.<address|stat_prefix>.worker(_<id>).*
  // listener_manager.worker(_<id>).*
  // server.worker(_<id>).*
  // thread_local_cluster_manager.worker(_<id>).*
  addRe2(
      WORKER_ID,
      R"(^(?:listener\.(?:<ADDRESS>|<TAG_VALUE>)|server|listener_manager|thread_local_cluster_manager)\.worker(_(\d+))\.)",
      "");

  // listener.(<address|stat_prefix>.)*, but specifically excluding "admin"
  addRe2(LISTENER_ADDRESS, R"(^listener\.((<ADDRESS>|<TAG_VALUE>)\.))", "", "admin");

  // vhost.(<virtual host name>.)*
  addTokenized(VIRTUAL_HOST, "vhost.$.**");

  // mongo.(<stat_prefix>.)*
  addTokenized(MONGO_PREFIX, "mongo.$.**");

  // http.[<stat_prefix>.]rds.(<route_config_name>.)<base_stat>
  // Note: <route_config_name> can contain dots thus we have to maintain full
  // match.
  addRe2(RDS_ROUTE_CONFIG, R"(^http\.<TAG_VALUE>\.rds\.((<ROUTE_CONFIG_NAME>)\.)\w+?$)", ".rds.");

  // http.[<stat_prefix>.]scoped_rds.(<scoped_route_config_name>.)<base_stat>
  addRe2(SCOPED_RDS_CONFIG,
         R"(^http\.<TAG_VALUE>\.scoped_rds\.((<SCOPED_ROUTE_CONFIG_NAME>)\.)\w+?$)",
         ".scoped_rds.");

  // vhost.[<virtual host name>.]route.(<route_stat_prefix>.)*
  addTokenized(ROUTE, "vhost.*.route.$.**");

  // thrift.(<stat_prefix>.)*
  addTokenized(THRIFT_PREFIX, "thrift.$.**");

  // redis.(<stat_prefix>.)*
  addTokenized(REDIS_PREFIX, "redis.$.**");

  // Module commands such as "json.set" may contain dots. When either the stat prefix or the
  // command could contain another ".command." separator, leave the removal capture empty.
  addRe2(REDIS_COMMAND,
         R"(^redis\..+?\.command\.(?:(?:.*\.)?command\..+\.|((.+)\.)))"
         R"((?:total|success|error|error_fault|delay_fault|latency)$)",
         ".command.");

  // (<stat_prefix>.).http_local_rate_limit.**
  addTokenized(LOCAL_HTTP_RATELIMIT_PREFIX, "$.http_local_rate_limit.**");

  // local_rate_limit.(<stat_prefix>.)
  addTokenized(LOCAL_NETWORK_RATELIMIT_PREFIX, "local_rate_limit.$.**");

  // listener_local_rate_limit.(<stat_prefix>.)
  addTokenized(LOCAL_LISTENER_RATELIMIT_PREFIX, "listener_local_ratelimit.$.**");

  // dns_filter.(<stat_prefix>.).**
  addTokenized(DNS_FILTER_PREFIX, "dns_filter.$.**");

  // connection_limit.(<stat_prefix>.)*
  addTokenized(CONNECTION_LIMIT_PREFIX, "connection_limit.$.**");

  // mirror.(<stat_prefix>.)rq_<stat>
  // Note: <stat_prefix> can contain dots, so everything up to the final rq_ stat is extracted.
  addRe2(MIRROR_PREFIX, R"(^mirror\.((.+)\.)rq_\w+$)", "mirror.");

  // [http.|cluster.]<stat_prefix>.rbac.[<optional rules stat_prefix>.]policy.(<policy
  // name>.).(allowed|shadow_allowed|denied|shadow_denied)
  addRe2(
      RBAC_POLICY_NAME,
      R"(^(?:(?:http|cluster)\.)?<TAG_VALUE>\.rbac\.(?:<TAG_VALUE>\.)?policy\.((<TAG_VALUE>)\.)(allowed|shadow_allowed|denied|shadow_denied)$)");

  // (<stat_prefix>.).rbac.**
  addTokenized(RBAC_PREFIX, "$.rbac.**");

  // http.<stat_prefix>.rbac.(<rules_stat_prefix>.)* but excluding policy
  addRe2(RBAC_HTTP_PREFIX, R"(^http\.<TAG_VALUE>\.rbac\.((<TAG_VALUE>)\.).*?)", "", "policy");

  // <stat_prefix>.rbac.(<rules_stat_prefix>.)* but excluding policy, for the RBAC network filter.
  // The leading segment never matches "http." stats: the HTTP filter's prefix has a second
  // segment ahead of "rbac".
  addRe2(RBAC_RULES_PREFIX, R"(^<TAG_VALUE>\.rbac\.((<TAG_VALUE>)\.).*?)", "", "policy");

  // proxy_proto.(<stat_prefix>.)**
  addRe2(PROXY_PROTOCOL_PREFIX, R"(^proxy_proto\.((<TAG_VALUE>)\.).+$)", "", "versions");

  // proxy_proto.([<optional stat_prefix>.]versions.v(<version_number>).)(found|disallowed|error)
  //
  // Strips out:  [<optional stat_prefix>.]versions.v(<version_number>).
  // Leaving: proxy_proto.(found|disallowed|error)
  addRe2(PROXY_PROTOCOL_VERSION,
         R"(^proxy_proto\.((?:<TAG_VALUE>\.)?versions\.v(<PROXY_PROTOCOL_VERSION>)\.)\w+$)");

  // grpc.(<stat_prefix>).**
  addTokenized(GOOGLE_GRPC_CLIENT_PREFIX, "grpc.$.**");
  // Capture the full client prefix before the counter in a subscription scope.
  addRe2(GOOGLE_GRPC_CLIENT_PREFIX, R"(^listener_manager\.lds\.grpc\.((.+)\.)<GOOGLE_GRPC_STAT>$)",
         ".grpc.");
  addRe2(GOOGLE_GRPC_CLIENT_PREFIX, R"(^sds\.<RESOURCE_GRPC_CLIENT><GOOGLE_GRPC_STAT>$)", ".grpc.");
  addRe2(GOOGLE_GRPC_CLIENT_PREFIX,
         R"(^extension_config_discovery\.<TAG_VALUE>\.<RESOURCE_GRPC_CLIENT><GOOGLE_GRPC_STAT>$)",
         ".grpc.");

  // listener.[<address>.]ssl.certificate.(<cert_name>).<metric_name> or
  // cluster.[<cluster_name>.]ssl.certificate.(<cert_name>).<metric_name>
  addRe2(TLS_CERTIFICATE,
         R"(^<LISTENER_OR_CLUSTER_WITH_NAME>\.ssl\.certificate\.((<TAG_VALUE>)\.).*$)",
         ".ssl.certificate");

  // sds.[<resource_name>.]**
  addRe2(XDS_RESOURCE_NAME, R"(^sds\.((<TAG_VALUE>)\.).+)");
}

void TagNameValues::addRe2(const std::string& name, const std::string& regex,
                           const std::string& substr, const std::string& negative_matching_value) {
  descriptor_vec_.emplace_back(
      Descriptor{name, expandRegex(regex), substr, negative_matching_value, Regex::Type::Re2});
}

void TagNameValues::addTokenized(const std::string& name, const std::string& tokens) {
  tokenized_descriptor_vec_.emplace_back(TokenizedDescriptor{name, tokens});
}

} // namespace Config
} // namespace Envoy
