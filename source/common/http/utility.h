#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "envoy/common/regex.h"
#include "envoy/config/core/v3/http_uri.pb.h"
#include "envoy/config/core/v3/protocol.pb.h"
#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/formatter/substitution_formatter.h"
#include "envoy/grpc/status.h"
#include "envoy/http/codes.h"
#include "envoy/http/filter.h"
#include "envoy/http/message.h"
#include "envoy/http/metadata_interface.h"
#include "envoy/http/query_params.h"
#include "envoy/network/connection.h"
#include "envoy/stream_info/stream_info.h"

#include "source/common/http/exception.h"
#include "source/common/http/http_option_limits.h"
#include "source/common/http/status.h"

#include "absl/functional/function_ref.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Http {
namespace Utility {

/**
 * Well-known HTTP ALPN values.
 */
class AlpnNameValues {
public:
  const std::string Http10 = "http/1.0";
  const std::string Http11 = "http/1.1";
  const std::string Http2 = "h2";
  const std::string Http2c = "h2c";
  const std::string Http3 = "h3";
};

using AlpnNames = ConstSingleton<AlpnNameValues>;

} // namespace Utility
} // namespace Http

namespace Http2 {
namespace Utility {

/**
 * Validates settings/options already set in |options| and initializes any remaining fields with
 * defaults.
 */
absl::StatusOr<envoy::config::core::v3::Http2ProtocolOptions>
initializeAndValidateOptions(const envoy::config::core::v3::Http2ProtocolOptions& options);

absl::StatusOr<envoy::config::core::v3::Http2ProtocolOptions>
initializeAndValidateOptions(const envoy::config::core::v3::Http2ProtocolOptions& options,
                             bool hcm_stream_error_set,
                             const Protobuf::BoolValue& hcm_stream_error);
} // namespace Utility
} // namespace Http2
namespace Http3 {
namespace Utility {

envoy::config::core::v3::Http3ProtocolOptions
initializeAndValidateOptions(const envoy::config::core::v3::Http3ProtocolOptions& options,
                             bool hcm_stream_error_set,
                             const Protobuf::BoolValue& hcm_stream_error);

} // namespace Utility
} // namespace Http3
namespace Http {
namespace Utility {

enum UrlComponents {
  UcSchema = 0,
  UcHost = 1,
  UcPort = 2,
  UcPath = 3,
  UcQuery = 4,
  UcFragment = 5,
  UcUserinfo = 6,
  UcMax = 7
};

/**
 * Given a fully qualified URL, splits the string_view provided into scheme,
 * host and path with query parameters components.
 */

class Url {
public:
  bool initialize(absl::string_view absolute_url, bool is_connect_request);
  absl::string_view scheme() const { return scheme_; }
  absl::string_view hostAndPort() const { return host_and_port_; }
  absl::string_view pathAndQueryParams() const { return path_and_query_params_; }

  void setPathAndQueryParams(absl::string_view path_and_query_params) {
    path_and_query_params_ = path_and_query_params;
  }

  /** Returns the fully qualified URL as a string. */
  std::string toString() const;

  bool containsFragment();
  bool containsUserinfo();

private:
  absl::string_view scheme_;
  absl::string_view host_and_port_;
  absl::string_view path_and_query_params_;
  uint8_t component_bitmap_;
};

class PercentEncoding {
public:
  /**
   * Encodes string view to its percent encoded representation. Non-visible ASCII is always escaped,
   * in addition to a given list of reserved chars.
   *
   * @param value supplies string to be encoded.
   * @param reserved_chars list of reserved chars to escape. By default the escaped chars in
   *        https://github.com/grpc/grpc/blob/master/doc/PROTOCOL-HTTP2.md#responses are used.
   * @return std::string percent-encoded string.
   */
  static std::string encode(absl::string_view value, absl::string_view reserved_chars = "%");

  /**
   * Decodes string view from its percent encoded representation.
   * @param encoded supplies string to be decoded.
   * @return std::string decoded string https://tools.ietf.org/html/rfc3986#section-2.1.
   */
  static std::string decode(absl::string_view encoded);

  /**
   * Encodes string view for storing it as a query parameter according to the
   * x-www-form-urlencoded spec:
   * https://www.w3.org/TR/html5/forms.html#application/x-www-form-urlencoded-encoding-algorithm
   * @param value supplies string to be encoded.
   * @return std::string encoded string according to
   * https://www.w3.org/TR/html5/forms.html#application/x-www-form-urlencoded-encoding-algorithm
   *
   * Summary:
   * The x-www-form-urlencoded spec mandates that all ASCII codepoints are %-encoded except the
   * following: ALPHA | DIGIT | * | - | . | _
   *
   * NOTE: the space character is encoded as %20, NOT as the + character
   */
  static std::string urlEncode(absl::string_view value);

  /**
   * Exactly the same as above, but returns false when it finds a character that should be %-encoded
   * but is not.
   */
  static bool queryParameterIsUrlEncoded(absl::string_view value);

  /**
   * Decodes string view that represents URL in x-www-form-urlencoded query parameter.
   * @param encoded supplies string to be decoded.
   * @return std::string decoded string compliant with https://datatracker.ietf.org/doc/html/rfc3986
   *
   * This function decodes a query parameter assuming it is a URL. It only decodes characters
   * permitted in the URL - the unreserved and reserved character sets.
   * unreserved-set := ALPHA | DIGIT | - | . | _ | ~
   * reserved-set := sub-delims | gen-delims
   * sub-delims := ! | $ | & | ` | ( | ) | * | + | , | ; | =
   * gen-delims := : | / | ? | # | [ | ] | @
   *
   * The following characters are not decoded:
   * ASCII controls <= 0x1F, space, DEL (0x7F), extended ASCII > 0x7F
   * As well as the following characters without defined meaning in URL
   * " | < | > | \ | ^ | { | }
   * and the "pipe" `|` character
   */
  static std::string urlDecodeQueryParameter(absl::string_view encoded);

private:
  // Encodes string view to its percent encoded representation, with start index.
  static std::string encode(absl::string_view value, const size_t index,
                            const absl::flat_hash_set<char>& reserved_char_set);
};

/**
 * Append to x-forwarded-for header.
 * @param headers supplies the headers to append to.
 * @param remote_address supplies the remote address to append.
 */
void appendXff(RequestHeaderMap& headers, const Network::Address::Instance& remote_address);

/**
 * Append to via header.
 * @param headers supplies the headers to append to.
 * @param via supplies the via header to append.
 */
void appendVia(RequestOrResponseHeaderMap& headers, const std::string& via);

/**
 * Update authority with the specified hostname.
 * @param headers headers where authority should be updated.
 * @param hostname hostname that authority should be updated with.
 * @param append_xfh append the original authority to the x-forwarded-host header.
 * @param keep_old insert the original authority in the x-envoy-original-host header.
 */
void updateAuthority(RequestHeaderMap& headers, absl::string_view hostname, bool append_xfh,
                     bool keep_old);

/**
 * Creates an SSL (https) redirect path based on the input host and path headers.
 * @param headers supplies the request headers.
 * @return std::string the redirect path.
 */
std::string createSslRedirectPath(const RequestHeaderMap& headers);

/**
 * Finds the start of the query string in a path
 * @param path supplies a HeaderString& to search for the query string
 * @return absl::string_view starting at the beginning of the query string,
 *         or a string_view starting at the end of the path if there was
 *         no query string.
 */
absl::string_view findQueryStringStart(const HeaderString& path);

/**
 * Returns the path without the query string.
 * @param path supplies a HeaderString& possibly containing a query string.
 * @return std::string the path without query string.
 */
std::string stripQueryString(const HeaderString& path);
absl::string_view stripQueryStringView(absl::string_view path);

/**
 * Parse a particular value out of a cookie
 * @param headers supplies the headers to get the cookie from.
 * @param key the key for the particular cookie value to return
 * @return std::string the parsed cookie value, or "" if none exists
 **/
std::string parseCookieValue(const HeaderMap& headers, const std::string& key);

/**
 * Parse cookies from header into a map.
 * @param headers supplies the headers to get cookies from.
 * @param key_filter predicate that returns true for every cookie key to be included.
 * @return absl::flat_hash_map cookie map.
 **/
absl::flat_hash_map<std::string, std::string>
parseCookies(const RequestHeaderMap& headers,
             const std::function<bool(absl::string_view)>& key_filter);

/**
 * Parse cookies from header into a map.
 * @param headers supplies the headers to get cookies from.
 * @return absl::flat_hash_map cookie map.
 **/
absl::flat_hash_map<std::string, std::string> parseCookies(const RequestHeaderMap& headers);

/**
 * Parse a particular value out of a set-cookie
 * @param headers supplies the headers to get the set-cookie from.
 * @param key the key for the particular set-cookie value to return
 * @return std::string the parsed set-cookie value, or "" if none exists
 **/
std::string parseSetCookieValue(const HeaderMap& headers, const std::string& key);

/**
 * Produce the value for a Set-Cookie header with the given parameters.
 * @param name is the name of the cookie that is being set.
 * @param value the value to set the cookie to; this value is trusted.
 * @param path the path for the cookie, or the empty string to not set a path.
 * @param max_age the length of time for which the cookie is valid, or zero
 * @param httponly true if the cookie should have HttpOnly appended.
 * to create a session cookie.
 * @return std::string a valid Set-Cookie header value string
 */
std::string makeSetCookieValue(absl::string_view name, absl::string_view value,
                               absl::string_view path, std::chrono::seconds max_age, bool httponly,
                               absl::Span<const CookieAttribute> attributes);

/**
 * Remove a particular key value pair from a cookie.
 * @param headers supplies the headers to remove the cookie pair from.
 * @param key the key for the particular cookie value to remove.
 */
void removeCookieValue(HeaderMap& headers, const std::string& key);

/**
 * Get the response status from the response headers.
 * @param headers supplies the headers to get the status from.
 * @return uint64_t the response code or returns 0 if headers are invalid.
 */
uint64_t getResponseStatus(const ResponseHeaderMap& headers);

/**
 * Get the response status from the response headers.
 * @param headers supplies the headers to get the status from.
 * @return std::optional<uint64_t> the response code or std::nullopt if the headers are invalid.
 */
std::optional<uint64_t> getResponseStatusOrNullopt(const ResponseHeaderMap& headers);

/**
 * Determine whether these headers are a valid Upgrade request or response.
 * This function returns true if the following HTTP headers and values are present:
 * - Connection: Upgrade
 * - Upgrade: [any value]
 */
bool isUpgrade(const RequestOrResponseHeaderMap& headers);

/**
 * @return true if this is a CONNECT request with a :protocol header present, false otherwise.
 */
bool isH2UpgradeRequest(const RequestHeaderMap& headers);

/**
 * @return true if this is a CONNECT request with a :protocol header present, false otherwise.
 */
bool isH3UpgradeRequest(const RequestHeaderMap& headers);

/**
 * Determine whether this is a WebSocket Upgrade request or response.
 * This function returns true if the following HTTP headers and values are present:
 * - Connection: Upgrade
 * - Upgrade: websocket
 */
bool isWebSocketUpgradeRequest(const RequestOrResponseHeaderMap& headers);

/**
 * Removes tokens from `Upgrade` header matching one of the matchers. Removes the `Upgrade`
 * header if result is empty.
 */
void removeUpgrade(RequestOrResponseHeaderMap& headers,
                   const std::vector<Matchers::StringMatcherPtr>& matchers);

/**
 * Removes `tokens_to_remove` from the `Connection` header, if present and part of a comma separated
 * set of values. Removes the `Connection` header if it only contains `tokens_to_remove`.
 */
void removeConnectionUpgrade(RequestOrResponseHeaderMap& headers,
                             const StringUtil::CaseUnorderedSet& tokens_to_remove);

struct EncodeFunctions {
  // Function to modify locally generated response headers.
  std::function<void(ResponseHeaderMap& headers)> modify_headers_;
  // Function to rewrite locally generated response.
  std::function<void(ResponseHeaderMap& response_headers, Code& code, std::string& body,
                     absl::string_view& content_type)>
      rewrite_;
  // Function to encode response headers.
  std::function<void(ResponseHeaderMapPtr&& headers, bool end_stream)> encode_headers_;
  // Function to encode the response body.
  std::function<void(Buffer::Instance& data, bool end_stream)> encode_data_;
};

struct LocalReplyData {
  // Tells if this is a response to a gRPC request.
  bool is_grpc_;
  // Supplies the HTTP response code.
  Code response_code_;
  // Supplies the optional body text which is returned.
  absl::string_view body_text_;
  // gRPC status code to override the httpToGrpcStatus mapping with.
  const std::optional<Grpc::Status::GrpcStatus> grpc_status_;
  // Tells if this is a response to a HEAD request.
  bool is_head_request_ = false;
};

// Prepared local reply after modifying headers and rewriting body.
struct PreparedLocalReply {
  bool is_grpc_request_ = false;
  bool is_head_request_ = false;
  ResponseHeaderMapPtr response_headers_;
  std::string response_body_;
  // Function to encode response headers.
  std::function<void(ResponseHeaderMapPtr&& headers, bool end_stream)> encode_headers_;
  // Function to encode the response body.
  std::function<void(Buffer::Instance& data, bool end_stream)> encode_data_;
};

using PreparedLocalReplyPtr = std::unique_ptr<PreparedLocalReply>;

/**
 * This function creates a local reply using the provided functions.
 *
 * @param is_aborted supplies a predicate that returns true if the stream is reset or aborted.
 * @param encode_functions supplies the functions that encode the response headers and body.
 * @param local_reply_data supplies the data that generates the reply.
 */
void sendLocalReply(absl::FunctionRef<bool()> is_aborted, const EncodeFunctions& encode_functions,
                    const LocalReplyData& local_reply_data);

/**
 * Prepares a locally generated response.
 *
 * @param encode_functions supplies the functions to encode response body and headers.
 * @param local_reply_data struct which keeps data related to generate reply.
 */
PreparedLocalReplyPtr prepareLocalReply(const EncodeFunctions& encode_functions,
                                        const LocalReplyData& local_reply_data);
/**
 * This function encodes a prepared local reply.
 *
 * @param is_aborted supplies a predicate that returns true if encoding headers reset or aborted the
 *                   stream.
 * @param prepared_local_reply supplies the local reply to encode.
 */
void encodeLocalReply(absl::FunctionRef<bool()> is_aborted,
                      PreparedLocalReplyPtr prepared_local_reply);

struct GetLastAddressFromXffInfo {
  // Last valid address pulled from the XFF header.
  Network::Address::InstanceConstSharedPtr address_;
  // Whether this address can be used to determine if it's an internal request.
  bool allow_trusted_address_checks_;
};

/**
 * Checks if the remote address is contained by one of the trusted proxy CIDRs.
 * @param remote the remote address
 * @param trusted_cidrs the list of CIDRs which are considered trusted proxies
 * @return whether the remote address is a trusted proxy
 */
bool remoteAddressIsTrustedProxy(const Envoy::Network::Address::Instance& remote,
                                 absl::Span<const Network::Address::CidrRange> trusted_cidrs);

/**
 * Retrieves the last address in the x-forwarded-header after removing all trusted proxy addresses.
 * @param request_headers supplies the request headers
 * @param trusted_cidrs the list of CIDRs which are considered trusted proxies
 * @return GetLastAddressFromXffInfo information about the last address in the XFF header.
 *         @see GetLastAddressFromXffInfo for more information.
 */
GetLastAddressFromXffInfo
getLastNonTrustedAddressFromXFF(const Http::RequestHeaderMap& request_headers,
                                absl::Span<const Network::Address::CidrRange> trusted_cidrs);

/**
 * Retrieves the last IPv4/IPv6 address in the x-forwarded-for header.
 * @param request_headers supplies the request headers.
 * @param num_to_skip specifies the number of addresses at the end of the XFF header
 *        to ignore when identifying the "last" address.
 * @return GetLastAddressFromXffInfo information about the last address in the XFF header.
 *         @see GetLastAddressFromXffInfo for more information.
 */
GetLastAddressFromXffInfo getLastAddressFromXFF(const Http::RequestHeaderMap& request_headers,
                                                uint32_t num_to_skip = 0);

/**
 * Remove any headers nominated by the Connection header
 * Sanitize the TE header if it contains unsupported values
 *
 * @param headers the client request headers
 * @return whether the headers were sanitized successfully
 */
bool sanitizeConnectionHeader(Http::RequestHeaderMap& headers);

/**
 * Get the string for the given http protocol.
 * @param protocol for which to return the string representation.
 * @return string representation of the protocol.
 */
const std::string& getProtocolString(const Protocol p);

/**
 * Constructs the original URI sent from the client from
 * the request headers.
 * @param request headers from the original request
 * @param length to truncate the constructed URI's path
 */
std::string buildOriginalUri(const Http::RequestHeaderMap& request_headers,
                             std::optional<uint32_t> max_path_length);

/**
 * Extract scheme, host and path from a URI. The host may contain a port.
 * This function doesn't validate if the URI is valid. It only parses the URI with following
 * format: scheme://host/path.
 * If parts of the URI are missing, the corresponding output string may be empty.
 * @param the input URI string
 * @param the output scheme string
 * @param the output host string.
 * @param the output path string.
 */
void extractSchemeHostPathFromUri(const absl::string_view& uri, absl::string_view& scheme,
                                  absl::string_view& host, absl::string_view& path);
/**
 * Extract host and path from a URI. The host may contain port.
 * This function doesn't validate if the URI is valid. It only parses the URI with following
 * format: scheme://host/path.
 * If parts of the URI are missing, the corresponding output string may be empty.
 * @param the input URI string
 * @param the output host string.
 * @param the output path string.
 */
void extractHostPathFromUri(const absl::string_view& uri, absl::string_view& host,
                            absl::string_view& path);

/**
 * Takes a the path component from a file:/// URI and returns a local path for file access.
 * @param file_path if we have file:///foo/bar, the file_path is foo/bar. For file:///c:/foo/bar
 *                  it is c:/foo/bar. This is not prefixed with /.
 * @return std::string with absolute path for local access, e.g. /foo/bar, c:/foo/bar.
 */
std::string localPathFromFilePath(const absl::string_view& file_path);

/**
 * Prepare headers for a HttpUri.
 * @param the input URI
 * @param flag whether the :scheme header shall be generated according to the input URI
 * @return RequestMessage with headers set according to the input URI
 */
RequestMessagePtr prepareHeaders(const envoy::config::core::v3::HttpUri& http_uri,
                                 bool include_scheme = false);

/**
 * Returns string representation of StreamResetReason.
 */
const std::string resetReasonToString(const Http::StreamResetReason reset_reason);

/**
 * @return true if the reset reason means that the stream was reset because its connection failed
 * or was closed, rather than because of something specific to the stream.
 */
bool isConnectionResetReason(const Http::StreamResetReason reset_reason);

/**
 * @return the connection's transport failure reason to pass to stream reset callbacks on a
 * client-side connection-level reset of an internal listener connection, or empty otherwise.
 */
absl::string_view connectionResetDetails(const Network::Connection& connection,
                                         const Http::StreamResetReason reset_reason);

/**
 * Transforms the supplied headers from an HTTP/1 Upgrade request to an H2 style upgrade.
 * Changes the method to connection, moves the Upgrade to a :protocol header,
 * @param headers the headers to convert.
 */
void transformUpgradeRequestFromH1toH2(RequestHeaderMap& headers);

/**
 * Transforms the supplied headers from an HTTP/1 Upgrade request to an H3 style upgrade,
 * which is the same as the H2 upgrade.
 * @param headers the headers to convert.
 */
void transformUpgradeRequestFromH1toH3(RequestHeaderMap& headers);

/**
 * Transforms the supplied headers from an HTTP/1 Upgrade response to an H2 style upgrade response.
 * Changes the 101 upgrade response to a 200 for the CONNECT response.
 * @param headers the headers to convert.
 */
void transformUpgradeResponseFromH1toH2(ResponseHeaderMap& headers);

/**
 * Transforms the supplied headers from an HTTP/1 Upgrade response to an H3 style upgrade response,
 * which is the same as the H2 style upgrade.
 * @param headers the headers to convert.
 */
void transformUpgradeResponseFromH1toH3(ResponseHeaderMap& headers);

/**
 * Transforms the supplied headers from an H2 "CONNECT"-with-:protocol-header to an HTTP/1 style
 * Upgrade response.
 * @param headers the headers to convert.
 */
void transformUpgradeRequestFromH2toH1(RequestHeaderMap& headers);

/**
 * Transforms the supplied headers from an H3 "CONNECT"-with-:protocol-header to an HTTP/1 style
 * Upgrade response. Same as H2 upgrade response transform
 * @param headers the headers to convert.
 */
void transformUpgradeRequestFromH3toH1(RequestHeaderMap& headers);

/**
 * Transforms the supplied headers from an H2 "CONNECT success" to an HTTP/1 style Upgrade response.
 * The caller is responsible for ensuring this only happens on upgraded streams.
 * @param headers the headers to convert.
 * @param upgrade the HTTP Upgrade token.
 * @param websocket_key the Sec-WebSocket-Key of the HTTP/1 request, see websocketKeyForAccept().
 *        If not empty, the 101 response gets the Sec-WebSocket-Accept matching it.
 */
void transformUpgradeResponseFromH2toH1(ResponseHeaderMap& headers, absl::string_view upgrade,
                                        absl::string_view websocket_key = "");

/**
 * Transforms the supplied headers from an H2 "CONNECT success" to an HTTP/1 style Upgrade response.
 * The caller is responsible for ensuring this only happens on upgraded streams.
 * Same as H2 Upgrade response transform
 * @param headers the headers to convert.
 * @param upgrade the HTTP Upgrade token.
 * @param websocket_key the Sec-WebSocket-Key of the HTTP/1 request, see websocketKeyForAccept().
 */
void transformUpgradeResponseFromH3toH1(ResponseHeaderMap& headers, absl::string_view upgrade,
                                        absl::string_view websocket_key = "");

/**
 * An extended CONNECT (RFC 8441, RFC 9220) has no Sec-WebSocket-Key and its 200 response has no
 * Sec-WebSocket-Accept, which an HTTP/1.1 WebSocket client requires in the 101 made from it. The
 * codec that turns an HTTP/1.1 WebSocket upgrade into an extended CONNECT keeps this key, to pass
 * it to transformUpgradeResponseFromH2toH1() or transformUpgradeResponseFromH3toH1().
 * @param headers the HTTP/1 upgrade request headers.
 * @return the Sec-WebSocket-Key of a WebSocket upgrade, or an empty string.
 */
std::string websocketKeyForAccept(const RequestHeaderMap& headers);

/**
 * Retrieves the route specific config. Route specific config can be in a few
 * places, that are checked in order. The first config found is returned. The
 * order is:
 * - the routeEntry() (for config that's applied on weighted clusters)
 * - the route
 * - the virtual host object
 * - the route configuration
 *
 * To use, simply:
 *
 *     const auto* config =
 *         Utility::resolveMostSpecificPerFilterConfig<ConcreteType>(stream_callbacks_);
 *
 * See notes about config's lifetime below.
 *
 * @param callbacks The stream filter callbacks to check for route configs.
 *
 * @return The route config if found. nullptr if not found. The returned
 * pointer's lifetime is the same as the matched route.
 */
template <class ConfigType>
const ConfigType* resolveMostSpecificPerFilterConfig(const Http::StreamFilterCallbacks* callbacks) {
  static_assert(std::is_base_of<Router::RouteSpecificFilterConfig, ConfigType>::value,
                "ConfigType must be a subclass of Router::RouteSpecificFilterConfig");
  ASSERT(callbacks != nullptr);
  return dynamic_cast<const ConfigType*>(callbacks->mostSpecificPerFilterConfig());
}

/**
 * Return all the available per route filter configs.
 *
 * @param callbacks The stream filter callbacks to check for route configs.
 *
 * @return all the available per route config in ascending order of specificity (i.e., route table
 * first, then virtual host, then per route).
 */
template <class ConfigType>
absl::InlinedVector<std::reference_wrapper<const ConfigType>, 4>
getAllPerFilterConfig(const Http::StreamFilterCallbacks* callbacks) {
  ASSERT(callbacks != nullptr);

  absl::InlinedVector<std::reference_wrapper<const ConfigType>, 4> all_configs;

  for (const auto* config : callbacks->perFilterConfigs()) {
    const ConfigType* typed_config = dynamic_cast<const ConfigType*>(config);
    if (typed_config == nullptr) {
      ENVOY_LOG_MISC(debug, "Failed to retrieve the correct type of route specific filter config");
      continue;
    }
    all_configs.push_back(*typed_config);
  }

  return all_configs;
}

struct AuthorityAttributes {
  // whether parsed authority is pure ip address(IPv4/IPv6), if it is true
  // passed that are not FQDN
  bool is_ip_address_{};

  // If parsed authority has host, that is stored here.
  absl::string_view host_;

  // If parsed authority has port, that is stored here.
  std::optional<uint16_t> port_;
};

/**
 * Parse passed authority, and get that is valid FQDN or IPv4/IPv6 address, hostname and port value.
 * @param host host/authority
 * @return hostname parse result. that includes whether host is IP Address, hostname and port value.
 */
AuthorityAttributes parseAuthority(absl::string_view host);

/**
 * It validates RetryPolicy defined in core api. It will return an error status if invalid.
 * @param retry_policy core retry policy
 */
absl::Status validateCoreRetryPolicy(const envoy::config::core::v3::RetryPolicy& retry_policy);

/**
 * It returns RetryPolicy defined in core api to route api.
 * @param retry_policy core retry policy
 * @param retry_on this specifies when retry should be invoked.
 * @return route retry policy
 */
envoy::config::route::v3::RetryPolicy
convertCoreToRouteRetryPolicy(const envoy::config::core::v3::RetryPolicy& retry_policy,
                              const std::string& retry_on);

/**
 * @param request_headers the request header to be looked into.
 * @return true if the request method is safe as defined in
 * https://www.rfc-editor.org/rfc/rfc7231#section-4.2.1
 *
 * This is narrower than the RFC definition: callers also rely on a safe request having no
 * content, so a method that is safe but always carries content is excluded. See the TODO in the
 * implementation.
 */
bool isSafeRequest(const Http::RequestHeaderMap& request_headers);

/**
 * @param value: the value of the referer header field
 * @return true if the given value conforms to RFC specifications
 * https://www.rfc-editor.org/rfc/rfc7231#section-5.5.2
 */
bool isValidRefererValue(absl::string_view value);

/**
 * Return the GatewayTimeout HTTP code to indicate the request is full received.
 */
Http::Code maybeRequestTimeoutCode(bool remote_decode_complete);

/**
 * Container for route config elements that pertain to a redirect.
 */
struct RedirectConfig {
  const std::string scheme_redirect_;
  const std::string host_redirect_;
  const std::string port_redirect_;
  const std::string path_redirect_;
  const std::string prefix_rewrite_redirect_;
  const std::string regex_rewrite_redirect_substitution_;
  Regex::CompiledMatcherPtr regex_rewrite_redirect_;
  Formatter::FormatterPtr path_rewrite_formatter_;
  // Keep small members (bools and enums) at the end of class, to reduce alignment overhead.
  const bool path_redirect_has_query_;
  const bool https_redirect_;
  const bool strip_query_;
};

/**
 * Validates the provided scheme is valid (either http or https)
 * @param scheme the scheme to validate
 * @return bool true if the scheme is valid.
 */
bool schemeIsValid(const absl::string_view scheme);

/**
 * @param scheme the scheme to validate
 * @return bool true if the scheme is http.
 */
bool schemeIsHttp(const absl::string_view scheme);

/**
 * @param scheme the scheme to validate
 * @return bool true if the scheme is https.
 */
bool schemeIsHttps(const absl::string_view scheme);

/*
 * Compute new path based on RedirectConfig.
 */
std::string newUri(::Envoy::OptRef<const RedirectConfig> redirect_config,
                   const Http::RequestHeaderMap& headers);

/*
 * Compute new URI, evaluating formatter to derive the path. Falls back to newUri if the formatter
 * produces an empty path.
 */
std::string newUriWithFormatter(OptRef<const RedirectConfig> redirect_config,
                                const Http::RequestHeaderMap& headers,
                                const Formatter::Formatter& formatter,
                                const StreamInfo::StreamInfo& stream_info);

} // namespace Utility
} // namespace Http
} // namespace Envoy
