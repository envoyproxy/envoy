#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "envoy/config/core/v3/base.pb.h"
#include "envoy/grpc/async_client.h"
#include "envoy/grpc/async_client_manager.h"
#include "envoy/http/filter.h"
#include "envoy/http/header_map.h"
#include "envoy/http/protocol.h"
#include "envoy/network/address.h"
#include "envoy/network/connection.h"
#include "envoy/network/filter.h"
#include "envoy/service/auth/v3/attribute_context.pb.h"
#include "envoy/service/auth/v3/external_auth.pb.h"
#include "envoy/tracing/tracer.h"
#include "envoy/upstream/cluster_manager.h"

#include "source/common/common/hash.h"
#include "source/common/common/logger.h"
#include "source/common/common/matchers.h"
#include "source/common/http/async_client_impl.h"
#include "source/common/singleton/const_singleton.h"

#include "absl/container/flat_hash_set.h"
#include "absl/hash/hash.h"
#include "absl/strings/match.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace ExtAuthz {

class Matcher;
using MatcherSharedPtr = std::shared_ptr<Matcher>;

/**
 *  Matchers describe the rules for matching authorization request and response headers.
 */
class Matcher {
public:
  virtual ~Matcher() = default;

  /**
   * Returns whether or not the header key matches the rules of the matcher.
   *
   * @param key supplies the header key to be evaluated.
   */
  virtual bool matches(absl::string_view key) const PURE;
};

class HeaderKeyMatcher : public Matcher {
public:
  /**
   * Creates a matcher that matches no key.
   */
  HeaderKeyMatcher() = default;

  /**
   * @param list supplies the patterns a key is matched against.
   * @param context supplies the context the non-exact patterns are created with.
   * @param exact_keys supplies more keys that match as case-sensitive exact patterns.
   */
  HeaderKeyMatcher(const envoy::type::matcher::v3::ListStringMatcher& list,
                   Server::Configuration::CommonFactoryContext& context,
                   const std::vector<Http::LowerCaseString>& exact_keys = {});

  bool matches(absl::string_view key) const override;

private:
  // The hash set uses a custom hash as is and tags each slot with its top 7 bits. djb2 leaves those
  // bits nearly equal for short keys and for keys that differ only in their last characters, so
  // its result is mixed again.
  struct CaseInsensitiveHash {
    using is_transparent = void; // NOLINT(readability-identifier-naming)
    size_t operator()(absl::string_view key) const {
      return absl::HashOf(HashUtil::djb2CaseInsensitiveHash(key));
    }
  };

  struct CaseInsensitiveEqual {
    using is_transparent = void; // NOLINT(readability-identifier-naming)
    bool operator()(absl::string_view lhs, absl::string_view rhs) const {
      return absl::EqualsIgnoreCase(lhs, rhs);
    }
  };

  // The exact patterns are kept in hash sets, so a key costs a lookup per set rather than a match
  // per pattern.
  absl::flat_hash_set<std::string> exact_keys_;
  absl::flat_hash_set<std::string, CaseInsensitiveHash, CaseInsensitiveEqual>
      exact_keys_ignore_case_;
  // Every other pattern.
  std::vector<Matchers::StringMatcherPtr> matchers_;
};

class NotHeaderKeyMatcher : public Matcher {
public:
  NotHeaderKeyMatcher(const envoy::type::matcher::v3::ListStringMatcher& list,
                      Server::Configuration::CommonFactoryContext& context,
                      const std::vector<Http::LowerCaseString>& exact_keys = {});

  bool matches(absl::string_view key) const override;

private:
  const HeaderKeyMatcher matcher_;
};

/**
 * For creating ext_authz.proto (authorization) request.
 * CheckRequestUtils is used to extract attributes from the TCP/HTTP request
 * and fill out the details in the authorization protobuf that is sent to authorization
 * service.
 * The specific information in the request is as per the specification in the
 * data plane API.
 */
class CheckRequestUtils {
public:
  /**
   * createHttpCheck is used to extract the attributes from the stream and the http headers
   * and fill them up in the CheckRequest proto message.
   * @param callbacks supplies the Http stream context from which data can be extracted.
   * @param headers supplies the header map with http headers that will be used to create the
   *        check request.
   * @param request is the reference to the check request that will be filled up.
   * @param with_request_body when true, will add the request body to the check request.
   * @param pack_as_bytes when true, will set the check request body as bytes.
   * @param encode_raw_headers  when true, will set the check request headers as bytes.
   * @param include_peer_certificate whether to include the peer certificate in the check request.
   * @param include_tls_session whether to include the TLS session details in the check request.
   */
  static void createHttpCheck(const Envoy::Http::StreamDecoderFilterCallbacks* callbacks,
                              const Envoy::Http::RequestHeaderMap& headers,
                              Protobuf::Map<std::string, std::string>&& context_extensions,
                              envoy::config::core::v3::Metadata&& metadata_context,
                              envoy::config::core::v3::Metadata&& route_metadata_context,
                              envoy::service::auth::v3::CheckRequest& request,
                              uint64_t max_request_bytes, bool pack_as_bytes,
                              bool encode_raw_headers, bool include_peer_certificate,
                              bool include_tls_session,
                              const Protobuf::Map<std::string, std::string>& destination_labels,
                              const MatcherSharedPtr& allowed_headers_matcher,
                              const MatcherSharedPtr& disallowed_headers_matcher);

  /**
   * createTcpCheck is used to extract the attributes from the network layer and fill them up
   * in the CheckRequest proto message.
   * @param callbacks supplies the network layer context from which data can be extracted.
   * @param request is the reference to the check request that will be filled up.
   * @param include_peer_certificate whether to include the peer certificate in the check request.
   * @param include_tls_session whether to include the TLS session details in the check request.
   * @param destination_labels optional labels to include in the destination peer.
   * @param metadata_context metadata to pass to the ext_authz service.
   */
  static void createTcpCheck(const Network::ReadFilterCallbacks* callbacks,
                             envoy::service::auth::v3::CheckRequest& request,
                             bool include_peer_certificate, bool include_tls_session,
                             const Protobuf::Map<std::string, std::string>& destination_labels,
                             envoy::config::core::v3::Metadata&& metadata_context);

  static MatcherSharedPtr toRequestMatchers(const envoy::type::matcher::v3::ListStringMatcher& list,
                                            bool add_http_headers,
                                            Server::Configuration::CommonFactoryContext& context);

private:
  static void setAttrContextPeer(envoy::service::auth::v3::AttributeContext::Peer& peer,
                                 const Network::Connection& connection, const std::string& service,
                                 const bool local, bool include_certificate);
  static void setRequestTime(envoy::service::auth::v3::AttributeContext::Request& req,
                             const StreamInfo::StreamInfo& stream_info);
  static void setHttpRequest(envoy::service::auth::v3::AttributeContext::HttpRequest& httpreq,
                             const uint64_t stream_id, const StreamInfo::StreamInfo& stream_info,
                             const Buffer::Instance* decoding_buffer,
                             const Envoy::Http::RequestHeaderMap& headers,
                             uint64_t max_request_bytes, bool pack_as_bytes,
                             bool encode_raw_headers,
                             const MatcherSharedPtr& allowed_headers_matcher,
                             const MatcherSharedPtr& disallowed_headers_matcher);
  static void setAttrContextRequest(
      envoy::service::auth::v3::AttributeContext::Request& req, const uint64_t stream_id,
      const StreamInfo::StreamInfo& stream_info, const Buffer::Instance* decoding_buffer,
      const Envoy::Http::RequestHeaderMap& headers, uint64_t max_request_bytes, bool pack_as_bytes,
      bool encode_raw_headers, const MatcherSharedPtr& allowed_headers_matcher,
      const MatcherSharedPtr& disallowed_headers_matcher);
  static void setTLSSession(envoy::service::auth::v3::AttributeContext::TLSSession& session,
                            const Envoy::Network::Connection& connection);
  static std::string getHeaderStr(const Envoy::Http::HeaderEntry* entry);
  static Envoy::Http::HeaderMap::Iterate fillHttpHeaders(const Envoy::Http::HeaderEntry&, void*);
};

} // namespace ExtAuthz
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
