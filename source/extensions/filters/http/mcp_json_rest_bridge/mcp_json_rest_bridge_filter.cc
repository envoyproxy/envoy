#include "source/extensions/filters/http/mcp_json_rest_bridge/mcp_json_rest_bridge_filter.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

#include "envoy/extensions/filters/http/mcp_json_rest_bridge/v3/mcp_json_rest_bridge.pb.h"
#include "envoy/grpc/status.h"
#include "envoy/http/codes.h"
#include "envoy/http/filter.h"
#include "envoy/http/header_map.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/assert.h"
#include "source/common/common/base64.h"
#include "source/common/common/enum_to_int.h"
#include "source/common/common/json_escape_string.h"
#include "source/common/http/headers.h"
#include "source/common/http/utility.h"
#include "source/common/protobuf/utility.h"
#include "source/extensions/filters/common/mcp/constants.h"
#include "source/extensions/filters/common/mcp/request_validation.h"
#include "source/extensions/filters/http/mcp_json_rest_bridge/http_request_builder.h"
#include "source/extensions/filters/http/mcp_json_rest_bridge/sse_response_extractor.h"
#include "source/extensions/filters/http/mcp_json_rest_bridge/trace_context.h"

#include "absl/algorithm/container.h"
#include "absl/base/no_destructor.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"
#include "fmt/format.h"
#include "utf8_validity.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace McpJsonRestBridge {
namespace {

using ::envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpParamHeader;
using ::Envoy::Extensions::HttpFilters::McpJsonRestBridge::McpTraceContext;
using ::nlohmann::json;
namespace McpConstants = Envoy::Extensions::Filters::Common::Mcp::McpConstants;

constexpr uint32_t DEFAULT_MAX_REQUEST_BODY_SIZE = 1024 * 64;    // 64KB
constexpr uint32_t DEFAULT_MAX_RESPONSE_BODY_SIZE = 1024 * 1024; // 1MB

struct JsonParseResult {
  json value;
  bool has_duplicate_key{false};
};

// SAX DOM builder that aborts immediately on the first duplicate key within any JSON object scope,
// avoiding post-duplicate scanning and extra per-key set/copy overhead.
class DuplicateKeyRejectingDomParser : public json::json_sax_t {
public:
  bool null() override {
    emplaceValue(nullptr);
    return true;
  }
  bool boolean(bool val) override {
    emplaceValue(val);
    return true;
  }
  bool number_integer(number_integer_t val) override {
    emplaceValue(val);
    return true;
  }
  bool number_unsigned(number_unsigned_t val) override {
    emplaceValue(val);
    return true;
  }
  bool number_float(number_float_t val, const string_t& /*s*/) override {
    emplaceValue(val);
    return true;
  }
  bool string(string_t& val) override {
    emplaceValue(std::move(val));
    return true;
  }
  bool binary(binary_t& val) override {
    emplaceValue(std::move(val));
    return true;
  }

  bool start_object(std::size_t /*elements*/) override {
    ref_stack_.push_back(emplaceValue(json::object()));
    return true;
  }

  bool key(string_t& val) override {
    auto* obj = ref_stack_.back()->get_ptr<json::object_t*>();
    auto [it, inserted] = obj->try_emplace(std::move(val));
    if (!inserted) {
      has_duplicate_key_ = true;
      return false;
    }
    object_element_ = &it->second;
    return true;
  }

  bool end_object() override {
    ref_stack_.pop_back();
    return true;
  }

  bool start_array(std::size_t /*elements*/) override {
    ref_stack_.push_back(emplaceValue(json::array()));
    return true;
  }

  bool end_array() override {
    ref_stack_.pop_back();
    return true;
  }

  bool parse_error(std::size_t /*position*/, const std::string& /*last_token*/,
                   const nlohmann::detail::exception& /*ex*/) override {
    has_parse_error_ = true;
    return false;
  }

  bool hasDuplicateKey() const { return has_duplicate_key_; }
  bool hasParseError() const { return has_parse_error_; }
  json takeRoot() { return std::move(root_); }

private:
  template <typename Value> json* emplaceValue(Value&& val) {
    if (ref_stack_.empty()) {
      root_ = std::forward<Value>(val);
      return &root_;
    }
    if (ref_stack_.back()->is_array()) {
      return &ref_stack_.back()->emplace_back(std::forward<Value>(val));
    }
    *object_element_ = std::forward<Value>(val);
    return object_element_;
  }

  json root_;
  std::vector<json*> ref_stack_;
  json* object_element_{nullptr};
  bool has_duplicate_key_{false};
  bool has_parse_error_{false};
};

// Parses a JSON payload while short-circuiting on the first duplicate key within any JSON object
// scope.
JsonParseResult parseJsonRejectingDuplicateKeys(absl::string_view input) {
  DuplicateKeyRejectingDomParser sax;
  const bool ok = json::sax_parse(input, &sax);
  if (sax.hasDuplicateKey()) {
    return {json(json::value_t::discarded), /*has_duplicate_key=*/true};
  }
  if (!ok || sax.hasParseError()) {
    return {json(json::value_t::discarded), /*has_duplicate_key=*/false};
  }
  return {sax.takeRoot(), /*has_duplicate_key=*/false};
}

// Returns true for HTTP transport-level rejections sent before JSON-RPC decoding, which use
// plain-text bodies rather than JSON-RPC error envelopes.
bool isHttpTransportError(BridgeStatus status) {
  switch (status) {
  case BridgeStatus::HttpRequestMethodNotPost:
  case BridgeStatus::HttpRequestUnsupportedMediaType:
  case BridgeStatus::HttpRequestNotAcceptable:
    return true;
  default:
    return false;
  }
}

// Check if content type is text/event-stream, ignoring parameters like charset.
// HTTP Content-Type is case-insensitive.
bool isSseContentType(absl::string_view content_type) {
  absl::string_view normalized = StringUtil::trim(StringUtil::cropRight(content_type, ";"));
  return absl::EqualsIgnoreCase(normalized, Http::Headers::get().ContentTypeValues.TextEventStream);
}

const Http::LowerCaseString& traceparentHeader() {
  CONSTRUCT_ON_FIRST_USE(Http::LowerCaseString, "traceparent");
}

const Http::LowerCaseString& tracestateHeader() {
  CONSTRUCT_ON_FIRST_USE(Http::LowerCaseString, "tracestate");
}

const Http::LowerCaseString& baggageHeader() {
  CONSTRUCT_ON_FIRST_USE(Http::LowerCaseString, "baggage");
}

bool isStatelessMcpProtocolVersionSupported(absl::string_view protocol_version) {
  static const absl::NoDestructor<absl::flat_hash_set<absl::string_view>>
      supported_stateless_mcp_versions({
          McpConstants::MCP_VERSION_2026_07_28,
      });
  return supported_stateless_mcp_versions->contains(protocol_version);
}

bool isLegacyMcpProtocolVersionSupported(absl::string_view protocol_version) {
  static const absl::NoDestructor<absl::flat_hash_set<absl::string_view>>
      supported_legacy_mcp_versions({
          McpConstants::MCP_VERSION_2024_11_05,
          McpConstants::MCP_VERSION_2025_03_26,
          McpConstants::MCP_VERSION_2025_06_18,
          McpConstants::MCP_VERSION_2025_11_25,
      });
  return supported_legacy_mcp_versions->contains(protocol_version);
}

// Returns whether params._meta carries a string protocol version.
bool hasProtocolVersionMeta(const json& json_rpc) {
  if (!json_rpc.contains(McpConstants::PARAMS_FIELD) ||
      !json_rpc[McpConstants::PARAMS_FIELD].is_object()) {
    return false;
  }

  const auto& params = json_rpc[McpConstants::PARAMS_FIELD];
  if (!params.contains(McpConstants::META_FIELD) || !params[McpConstants::META_FIELD].is_object()) {
    return false;
  }

  const auto& meta = params[McpConstants::META_FIELD];
  return meta.contains(McpConstants::MCP_META_PROTOCOL_VERSION_FIELD) &&
         meta[McpConstants::MCP_META_PROTOCOL_VERSION_FIELD].is_string();
}

// A request with a stateless MCP-Protocol-Version header is stateless even if its protocol version
// metadata is missing or invalid, so that it is rejected rather than handled as a legacy request.
bool isStatelessProtocolRequest(const json& json_rpc,
                                std::optional<absl::string_view> header_protocol_version,
                                absl::string_view max_supported_protocol_version) {
  if (max_supported_protocol_version < McpConstants::MCP_VERSION_2026_07_28) {
    return false;
  }

  return hasProtocolVersionMeta(json_rpc) ||
         (header_protocol_version.has_value() &&
          isStatelessMcpProtocolVersionSupported(*header_protocol_version));
}

void addCompleteResultTypeIfStateless(json& response, bool is_stateless_request) {
  if (is_stateless_request && response.contains(McpConstants::RESULT_FIELD) &&
      response[McpConstants::RESULT_FIELD].is_object()) {
    response[McpConstants::RESULT_FIELD][McpConstants::RESULT_TYPE_FIELD] =
        McpConstants::RESULT_TYPE_COMPLETE;
  }
}

absl::StatusOr<json> getSessionId(const json& json_rpc) {
  if (auto it = json_rpc.find(McpConstants::ID_FIELD); it != json_rpc.end()) {
    if (it->is_number_integer() || it->is_string()) {
      return *it;
    }
    return absl::InvalidArgumentError("JSON-RPC request ID is not an integer or a string.");
  }
  return absl::InvalidArgumentError("JSON-RPC request (except notification) does not have an ID.");
}

json translateJsonRestResponseToJsonRpc(absl::string_view tool_call_response,
                                        const json& session_id, bool is_error,
                                        bool is_stateless_request) {
  json response{
      {McpConstants::JSONRPC_FIELD, McpConstants::JSONRPC_VERSION},
      {McpConstants::ID_FIELD, session_id},
      {McpConstants::RESULT_FIELD,
       {
           {McpConstants::CONTENT_FIELD,
            json::array({{{McpConstants::TYPE_FIELD, McpConstants::TEXT_FIELD},
                          {McpConstants::TEXT_FIELD, tool_call_response}}})},
           {McpConstants::IS_ERROR_FIELD, is_error},
       }},
  };

  if (is_stateless_request) {
    response[McpConstants::RESULT_FIELD][McpConstants::RESULT_TYPE_FIELD] =
        McpConstants::RESULT_TYPE_COMPLETE;
  }

  return response;
}

json generateInitializeResponse(const json& session_id, absl::string_view server_name,
                                absl::string_view protocol_version) {
  absl::string_view negotiated_protocol_version = McpConstants::MCP_VERSION_2025_11_25;
  if (isLegacyMcpProtocolVersionSupported(protocol_version)) {
    negotiated_protocol_version = protocol_version;
  }

  json ret;
  ret[McpConstants::JSONRPC_FIELD] = McpConstants::JSONRPC_VERSION;
  ret[McpConstants::ID_FIELD] = session_id;

  json result;
  result[McpConstants::PROTOCOL_VERSION_FIELD] = negotiated_protocol_version;
  // TODO(guoyilin42): Support list_changed from ServerToolConfig and description from ServerInfo.
  result[McpConstants::CAPABILITIES_FIELD][McpConstants::TOOLS_FIELD]
        [McpConstants::LIST_CHANGED_FIELD] = false;
  result[McpConstants::SERVER_INFO_FIELD][McpConstants::NAME_FIELD] = server_name;
  result[McpConstants::SERVER_INFO_FIELD][McpConstants::VERSION_FIELD] =
      McpConstants::DEFAULT_SERVER_VERSION;
  ret[McpConstants::RESULT_FIELD] = result;
  return ret;
}

absl::string_view cacheScopeToString(
    envoy::extensions::filters::http::mcp_json_rest_bridge::v3::CacheScope cache_scope) {
  switch (cache_scope) {
    PANIC_ON_PROTO_ENUM_SENTINEL_VALUES;
  case envoy::extensions::filters::http::mcp_json_rest_bridge::v3::CACHE_SCOPE_UNSPECIFIED:
  case envoy::extensions::filters::http::mcp_json_rest_bridge::v3::CACHE_SCOPE_PUBLIC:
    return McpConstants::CACHE_SCOPE_PUBLIC;
  case envoy::extensions::filters::http::mcp_json_rest_bridge::v3::CACHE_SCOPE_PRIVATE:
    return McpConstants::CACHE_SCOPE_PRIVATE;
  }
  PANIC_DUE_TO_CORRUPT_ENUM;
}

// TODO(Wenwei-Zhao): When newer MCP versions are added, advertise only versions
// up to ServerInfo.max_supported_protocol_version.
constexpr absl::string_view kSupportedMcpProtocolVersions[] = {
    McpConstants::MCP_VERSION_2024_11_05, McpConstants::MCP_VERSION_2025_03_26,
    McpConstants::MCP_VERSION_2025_06_18, McpConstants::MCP_VERSION_2025_11_25,
    McpConstants::MCP_VERSION_2026_07_28,
};

json generateServerDiscoverResponse(const json& session_id, absl::string_view server_name,
                                    uint64_t cache_ttl_ms, absl::string_view cache_scope) {
  json ret;
  ret[McpConstants::JSONRPC_FIELD] = McpConstants::JSONRPC_VERSION;
  ret[McpConstants::ID_FIELD] = session_id;

  json result;
  json supported_versions = json::array();
  for (const absl::string_view supported_version : kSupportedMcpProtocolVersions) {
    supported_versions.push_back(supported_version);
  }
  result[McpConstants::SUPPORTED_VERSIONS_FIELD] = supported_versions;

  result[McpConstants::CAPABILITIES_FIELD][McpConstants::TOOLS_FIELD]
        [McpConstants::LIST_CHANGED_FIELD] = false;
  result[McpConstants::META_FIELD][McpConstants::MCP_META_SERVER_INFO_FIELD]
        [McpConstants::NAME_FIELD] = server_name;
  result[McpConstants::META_FIELD][McpConstants::MCP_META_SERVER_INFO_FIELD]
        [McpConstants::VERSION_FIELD] = McpConstants::DEFAULT_SERVER_VERSION;

  result[McpConstants::TTL_MS_FIELD] = cache_ttl_ms;
  result[McpConstants::CACHE_SCOPE_FIELD] = cache_scope;
  result[McpConstants::RESULT_TYPE_FIELD] = McpConstants::RESULT_TYPE_COMPLETE;
  ret[McpConstants::RESULT_FIELD] = result;
  return ret;
}

json generateErrorJsonResponse(int error_code, absl::string_view error_message) {
  return json{
      {McpConstants::ERROR_CODE_FIELD, error_code},
      {McpConstants::ERROR_MESSAGE_FIELD, error_message},
  };
}

json generateUnsupportedProtocolVersionError(absl::string_view requested_version) {
  return json{
      {McpConstants::ERROR_CODE_FIELD, McpConstants::MCP_UNSUPPORTED_PROTOCOL_VERSION_ERROR_CODE},
      {McpConstants::ERROR_MESSAGE_FIELD, "Unsupported protocol version"},
      {McpConstants::ERROR_DATA_FIELD,
       {
           {McpConstants::REQUESTED_FIELD, requested_version},
           {McpConstants::SUPPORTED_FIELD, json::array({
                                               McpConstants::MCP_VERSION_2026_07_28,
                                               McpConstants::MCP_VERSION_2025_11_25,
                                               McpConstants::MCP_VERSION_2025_06_18,
                                               McpConstants::MCP_VERSION_2025_03_26,
                                               McpConstants::MCP_VERSION_2024_11_05,
                                           })},
       }},
  };
}

int getResponseCode(Http::ResponseHeaderMapOptConstRef response_headers) {
  if (!response_headers.has_value()) {
    return static_cast<int>(Http::Code::InternalServerError);
  }
  int status_code;
  if (!absl::SimpleAtoi(response_headers->getStatusValue(), &status_code)) {
    return static_cast<int>(Http::Code::InternalServerError);
  }
  return status_code;
}

bool validateRequestMcpVersion(absl::string_view method,
                               Http::RequestHeaderMapOptConstRef request_headers,
                               absl::string_view fallback_protocol_version) {
  static const absl::NoDestructor<Http::LowerCaseString> mcp_protocol_version_header(
      McpConstants::MCP_PROTOCOL_VERSION_HEADER);

  // The initialize request is not expected to have MCP protocol version header.
  // So we will not check the protocol version for this request.
  if (method == McpConstants::Methods::INITIALIZE) {
    return true;
  }

  absl::string_view protocol_version = fallback_protocol_version;
  if (request_headers.has_value()) {
    auto headers = request_headers->get(*mcp_protocol_version_header);
    if (!headers.empty()) {
      protocol_version = headers[0]->value().getStringView();
    }
  }

  return isLegacyMcpProtocolVersionSupported(protocol_version);
}

struct McpRequestHeader {
  enum class State { Missing, Present, Duplicate };

  State state;
  absl::string_view value;
};

McpRequestHeader getRequestHeader(Http::RequestHeaderMapOptConstRef request_headers,
                                  const Http::LowerCaseString& header) {
  if (!request_headers.has_value()) {
    return {McpRequestHeader::State::Missing, {}};
  }
  auto headers = request_headers->get(header);
  if (headers.empty()) {
    return {McpRequestHeader::State::Missing, {}};
  }
  if (headers.size() > 1) {
    return {McpRequestHeader::State::Duplicate, {}};
  }
  return {McpRequestHeader::State::Present, headers[0]->value().getStringView()};
}

std::optional<absl::string_view>
getRequestHeaderValue(Http::RequestHeaderMapOptConstRef request_headers,
                      const Http::LowerCaseString& header) {
  const McpRequestHeader request_header = getRequestHeader(request_headers, header);
  // Reject requests that are missing the header or carry multiple copies of it.
  if (request_header.state != McpRequestHeader::State::Present) {
    return std::nullopt;
  }
  return request_header.value;
}

std::optional<absl::string_view>
getRequestMcpMethodHeader(Http::RequestHeaderMapOptConstRef request_headers) {
  static const absl::NoDestructor<Http::LowerCaseString> mcp_method_header(
      McpConstants::MCP_METHOD_HEADER);

  return getRequestHeaderValue(request_headers, *mcp_method_header);
}

std::optional<absl::string_view>
getRequestMcpNameHeader(Http::RequestHeaderMapOptConstRef request_headers) {
  static const absl::NoDestructor<Http::LowerCaseString> mcp_name_header(
      McpConstants::MCP_NAME_HEADER);

  return getRequestHeaderValue(request_headers, *mcp_name_header);
}

std::optional<absl::string_view>
getRequestMcpProtocolVersionHeader(Http::RequestHeaderMapOptConstRef request_headers) {
  static const absl::NoDestructor<Http::LowerCaseString> mcp_protocol_version_header(
      McpConstants::MCP_PROTOCOL_VERSION_HEADER);

  return getRequestHeaderValue(request_headers, *mcp_protocol_version_header);
}

std::optional<std::string> decodeMcpHeaderValue(absl::string_view value) {
  // Only a value with the complete "=?base64?...?=" wrapper is Base64-encoded. Anything else,
  // including a value that starts with the prefix but lacks the suffix, is a literal.
  if (value.size() <
          McpConstants::MCP_BASE64_PREFIX.size() + McpConstants::MCP_BASE64_SUFFIX.size() ||
      !absl::StartsWith(value, McpConstants::MCP_BASE64_PREFIX) ||
      !absl::EndsWith(value, McpConstants::MCP_BASE64_SUFFIX)) {
    return std::string(value);
  }

  const absl::string_view payload =
      value.substr(McpConstants::MCP_BASE64_PREFIX.size(),
                   value.size() - McpConstants::MCP_BASE64_PREFIX.size() -
                       McpConstants::MCP_BASE64_SUFFIX.size());

  // An empty payload is the valid encoding of an empty string. Handle it here because
  // Base64::decode() also returns an empty string on failure.
  if (payload.empty()) {
    return std::string();
  }

  std::string decoded = Base64::decode(payload);
  if (decoded.empty()) {
    return std::nullopt;
  }
  return decoded;
}

std::optional<absl::string_view> getJsonRpcParamsName(const json& json_rpc) {
  const auto params_it = json_rpc.find(McpConstants::PARAMS_FIELD);
  if (params_it == json_rpc.end() || !params_it->is_object()) {
    return std::nullopt;
  }
  const auto name_it = params_it->find(McpConstants::NAME_FIELD);
  if (name_it == params_it->end() || !name_it->is_string()) {
    return std::nullopt;
  }
  return name_it->get<absl::string_view>();
}

McpRequestHeader getRequestMcpParamHeader(Http::RequestHeaderMapOptConstRef request_headers,
                                          const McpParamHeaderMapping& mapping) {
  return getRequestHeader(request_headers, mapping.header_name);
}

// Returns whether a raw Mcp-Param header value only contains characters that the MCP value encoding
// allows in a plain header value: visible ASCII (0x21-0x7E), space (0x20) and horizontal tab
// (0x09). Envoy's generic header validation also allows obs-text (0x80-0xFF), for example
// the UTF-8 bytes 0xC3 0xA9 for U+00E9. MCP requires such non-ASCII values to be
// Base64-encoded.
bool isValidMcpParamRawValue(absl::string_view value) {
  return absl::c_all_of(value, [](char c) {
    const auto byte = static_cast<unsigned char>(c);
    return byte == 0x09 || (byte >= 0x20 && byte <= 0x7E);
  });
}

// Returns the value at the literal property path inside the tools/call arguments, or nullptr when
// the argument is absent: a property on the path is missing, an intermediate value is not an
// object, or the value is null. Each path element is one literal property name.
const json* findMcpParamArgument(const json& arguments,
                                 const std::vector<std::string>& property_path) {
  const json* value = &arguments;
  for (const std::string& property : property_path) {
    if (!value->is_object()) {
      return nullptr;
    }
    const auto it = value->find(property);
    if (it == value->end()) {
      return nullptr;
    }
    value = &*it;
  }
  return value->is_null() ? nullptr : value;
}

// The largest magnitude of an integer Mcp-Param value. MCP requires integer values to be within
// -(2^53 - 1) and 2^53 - 1.
constexpr int64_t MCP_PARAM_MAX_SAFE_INTEGER = (int64_t{1} << 53) - 1;

// Parses a decoded Mcp-Param header value as an integer, exactly. MCP requires clients to send an
// integer as its decimal string representation, e.g. "42" or "-7", and servers to compare it
// numerically, so that e.g. "42.0" also equals 42. The value must therefore be a decimal number: an
// optional minus sign, decimal digits and an optional fraction. It must also be mathematically
// integral, i.e. the fraction only has zeros, and be within the safe integer range.
std::optional<int64_t> parseMcpParamHeaderInteger(absl::string_view value) {
  const bool negative = absl::ConsumePrefix(&value, "-");
  const size_t dot = value.find('.');
  const absl::string_view integer_digits = value.substr(0, dot);
  if (integer_digits.empty() || !absl::c_all_of(integer_digits, absl::ascii_isdigit)) {
    return std::nullopt;
  }
  if (dot != absl::string_view::npos) {
    const absl::string_view fraction_digits = value.substr(dot + 1);
    if (fraction_digits.empty() ||
        !absl::c_all_of(fraction_digits, [](char c) { return c == '0'; })) {
      return std::nullopt;
    }
  }
  uint64_t magnitude = 0;
  if (!absl::SimpleAtoi(integer_digits, &magnitude) ||
      magnitude > static_cast<uint64_t>(MCP_PARAM_MAX_SAFE_INTEGER)) {
    return std::nullopt;
  }
  const auto integer = static_cast<int64_t>(magnitude);
  return negative ? -integer : integer;
}

// Returns the integer value of a tools/call argument. The argument must be a JSON number that is
// mathematically integral, e.g. 42 or 42.0 but not 42.5, and within the safe integer range. JSON
// integers are checked exactly. Other JSON numbers are checked as parsed, which is also the value
// that is forwarded upstream.
std::optional<int64_t> getMcpParamArgumentInteger(const json& argument) {
  if (argument.is_number_unsigned()) {
    const auto integer = argument.get<uint64_t>();
    if (integer > static_cast<uint64_t>(MCP_PARAM_MAX_SAFE_INTEGER)) {
      return std::nullopt;
    }
    return static_cast<int64_t>(integer);
  }
  if (argument.is_number_integer()) {
    const auto integer = argument.get<int64_t>();
    if (integer < -MCP_PARAM_MAX_SAFE_INTEGER || integer > MCP_PARAM_MAX_SAFE_INTEGER) {
      return std::nullopt;
    }
    return integer;
  }
  if (argument.is_number_float()) {
    const auto number = argument.get<double>();
    if (!std::isfinite(number) || std::trunc(number) != number ||
        std::abs(number) > static_cast<double>(MCP_PARAM_MAX_SAFE_INTEGER)) {
      return std::nullopt;
    }
    return static_cast<int64_t>(number);
  }
  return std::nullopt;
}

// Returns whether a decoded Mcp-Param header value equals the argument value under the configured
// type. There is no coercion between types: e.g. a STRING mapping never matches a JSON number.
bool mcpParamValueMatches(McpParamHeader::Type type, const json& argument,
                          absl::string_view header_value) {
  switch (type) {
  case McpParamHeader::STRING:
    return argument.is_string() && argument.get_ref<const std::string&>() == header_value;
  case McpParamHeader::BOOLEAN:
    return argument.is_boolean() && header_value == (argument.get<bool>() ? "true" : "false");
  case McpParamHeader::INTEGER: {
    // Compared numerically, so e.g. the header value "42.0" matches the argument 42.
    const std::optional<int64_t> argument_integer = getMcpParamArgumentInteger(argument);
    const std::optional<int64_t> header_integer = parseMcpParamHeaderInteger(header_value);
    return argument_integer.has_value() && header_integer.has_value() &&
           *argument_integer == *header_integer;
  }
  default:
    // TYPE_UNSPECIFIED is rejected by config validation.
    return false;
  }
}

// Returns whether a configured Mcp-Param header agrees with its argument. The header must be absent
// when the argument is absent or null, and present with a valid, equal value otherwise.
bool mcpParamHeaderMatches(McpParamHeader::Type type, const json* argument,
                           const McpRequestHeader& header) {
  if (header.state == McpRequestHeader::State::Duplicate) {
    return false;
  }
  if (argument == nullptr) {
    return header.state == McpRequestHeader::State::Missing;
  }
  if (header.state == McpRequestHeader::State::Missing || !isValidMcpParamRawValue(header.value)) {
    return false;
  }
  const std::optional<std::string> header_value = decodeMcpHeaderValue(header.value);
  return header_value.has_value() && mcpParamValueMatches(type, *argument, *header_value);
}

// Builds the Mcp-Param header mappings of a tool. Fails when two mappings result in the same
// header name, i.e. when their names are equal ignoring case.
absl::StatusOr<std::vector<McpParamHeaderMapping>> buildMcpParamHeaderMappings(
    const envoy::extensions::filters::http::mcp_json_rest_bridge::v3::ToolConfig& tool) {
  std::vector<McpParamHeaderMapping> mappings;
  mappings.reserve(tool.mcp_param_headers_size());
  absl::flat_hash_set<std::string> header_names;
  for (const McpParamHeader& param : tool.mcp_param_headers()) {
    Http::LowerCaseString header_name(
        absl::StrCat(McpConstants::MCP_PARAM_HEADER_PREFIX, param.name()));
    if (!header_names.insert(header_name.get()).second) {
      return absl::InvalidArgumentError(
          fmt::format("Duplicate Mcp-Param header name: {} (tool: {})", param.name(), tool.name()));
    }
    mappings.push_back(McpParamHeaderMapping{
        std::move(header_name),
        std::vector<std::string>(param.property_path().begin(), param.property_path().end()),
        param.type()});
  }
  return mappings;
}

const std::vector<McpParamHeaderMapping>& noMcpParamHeaderMappings() {
  CONSTRUCT_ON_FIRST_USE(std::vector<McpParamHeaderMapping>);
}

void setTraceContextHeaders(Http::RequestHeaderMap& request_headers,
                            const McpTraceContext& trace_context) {
  if (!trace_context.traceparent().empty()) {
    request_headers.setCopy(traceparentHeader(), trace_context.traceparent());
    if (trace_context.tracestate().empty()) {
      request_headers.remove(tracestateHeader());
    } else {
      request_headers.setCopy(tracestateHeader(), trace_context.tracestate());
    }
  }

  if (!trace_context.baggage().empty()) {
    request_headers.setCopy(baggageHeader(), trace_context.baggage());
  }
}

std::array<EndpointKey, 4> getEndpointLookupKeys(absl::string_view host, absl::string_view path) {
  return {{
      {std::string(host), std::string(path)},
      {std::string(host), ""},
      {"", std::string(path)},
      {"", ""},
  }};
}

absl::StatusOr<std::optional<ToolListCacheConfig>> parseToolListCacheConfig(
    const envoy::extensions::filters::http::mcp_json_rest_bridge::v3::ToolsListLocal&
        tool_list_local) {
  if (!tool_list_local.has_cache_config()) {
    return std::nullopt;
  }
  ToolListCacheConfig result;
  const auto& cache_config = tool_list_local.cache_config();
  if (cache_config.has_ttl()) {
    absl::StatusOr<uint64_t> ttl_ms =
        DurationUtil::durationToMillisecondsNoThrow(cache_config.ttl());
    if (!ttl_ms.ok()) {
      return ttl_ms.status();
    }
    result.ttl_ms = *ttl_ms;
  }
  result.scope = cacheScopeToString(cache_config.cache_scope());
  return result;
}

} // namespace

absl::StatusOr<std::shared_ptr<McpJsonRestBridgeFilterConfig>>
McpJsonRestBridgeFilterConfig::create(
    const envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridge&
        proto_config) {
  // use new/shared_ptr() instead of make_shared() because constructor is private
  std::shared_ptr<McpJsonRestBridgeFilterConfig> config(
      new McpJsonRestBridgeFilterConfig(proto_config));
  auto status = config->initialize();
  if (!status.ok()) {
    return status;
  }
  return config;
}

McpJsonRestBridgeFilterConfig::McpJsonRestBridgeFilterConfig(
    const envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridge&
        proto_config)
    : proto_config_(proto_config), fallback_protocol_version_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
                                       proto_config_.server_info(), fallback_protocol_version,
                                       std::string(McpConstants::MCP_VERSION_2025_03_26))),
      max_supported_protocol_version_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(
          proto_config_.server_info(), max_supported_protocol_version,
          std::string(McpConstants::MCP_VERSION_2025_11_25))),
      max_request_body_size_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(proto_config_, max_request_body_size,
                                                             DEFAULT_MAX_REQUEST_BODY_SIZE)),
      max_response_body_size_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(proto_config_, max_response_body_size,
                                                              DEFAULT_MAX_RESPONSE_BODY_SIZE)),
      server_discovery_cache_ttl_ms_(PROTOBUF_GET_MS_OR_DEFAULT(
          proto_config_.server_info().server_discovery_cache_config(), ttl, 0)),
      server_discovery_cache_scope_(cacheScopeToString(
          proto_config_.server_info().server_discovery_cache_config().cache_scope())),
      clear_route_cache_(!proto_config_.disable_clear_route_cache()),
      reject_duplicate_keys_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(proto_config_, reject_duplicate_keys, false)) {}

absl::Status McpJsonRestBridgeFilterConfig::initialize() {
  const auto& tool_config = proto_config_.tool_config();
  std::string host = tool_config.default_server_info().host();
  std::string path = tool_config.default_server_info().path();
  if (host.empty() && path.empty()) {
    path = "/mcp";
  }
  EndpointKey key{host, path};
  auto& endpoint_config = endpoint_configs_[key];
  for (const auto& tool : tool_config.tools()) {
    absl::StatusOr<std::vector<McpParamHeaderMapping>> mcp_param_headers =
        buildMcpParamHeaderMappings(tool);
    if (!mcp_param_headers.ok()) {
      return mcp_param_headers.status();
    }
    if (!endpoint_config.tool_entries
             .try_emplace(tool.name(),
                          ToolEntry{tool.http_rule(), tool.text_content_streaming_enabled(), &tool,
                                    *std::move(mcp_param_headers)})
             .second) {
      // TODO(mkbehr): Allow config for how to handle duplicate tool names.
      return absl::InvalidArgumentError(
          fmt::format("Duplicate tool name: {} (host/path: {}, {})", tool.name(), host, path));
    }
    endpoint_config.tools.push_back(&tool);
  }
  if (tool_config.has_tool_list_http_rule()) {
    const auto& rule = tool_config.tool_list_http_rule();
    if (rule.get().empty() || !rule.put().empty() || !rule.post().empty() ||
        !rule.delete_().empty() || !rule.patch().empty() || !rule.body().empty()) {
      return absl::InvalidArgumentError(
          "tool_list_http_rule must be a GET request with an empty body");
    }
    endpoint_config.tool_list_http_rule = rule;
  }
  if (tool_config.has_tool_list_local()) {
    endpoint_config.tool_list_local = true;
    absl::StatusOr<std::optional<ToolListCacheConfig>> cache_config =
        parseToolListCacheConfig(tool_config.tool_list_local());
    if (!cache_config.ok()) {
      return cache_config.status();
    }
    endpoint_config.tool_list_cache_config = *cache_config;
  }

  ENVOY_LOG(debug, "Received MCP JSON REST Bridge config: {}", proto_config_.DebugString());
  return absl::OkStatus();
}

absl::StatusOr<envoy::extensions::filters::http::mcp_json_rest_bridge::v3::HttpRule>
McpJsonRestBridgeFilterConfig::getHttpRule(absl::string_view tool_name, absl::string_view host,
                                           absl::string_view path) const {
  for (const auto& key : getEndpointLookupKeys(host, path)) {
    auto it = endpoint_configs_.find(key);
    if (it != endpoint_configs_.end()) {
      auto tool_it = it->second.tool_entries.find(tool_name);
      if (tool_it != it->second.tool_entries.end()) {
        return tool_it->second.http_rule;
      }
    }
  }
  return absl::InvalidArgumentError(
      fmt::format("Failed to find http rule for tool_name: {}", tool_name));
}

bool McpJsonRestBridgeFilterConfig::textContentStreamingEnabled(absl::string_view tool_name,
                                                                absl::string_view host,
                                                                absl::string_view path) const {
  for (const auto& key : getEndpointLookupKeys(host, path)) {
    auto it = endpoint_configs_.find(key);
    if (it != endpoint_configs_.end()) {
      auto tool_it = it->second.tool_entries.find(tool_name);
      if (tool_it != it->second.tool_entries.end()) {
        return tool_it->second.text_content_streaming_enabled;
      }
    }
  }
  return false;
}

const std::vector<McpParamHeaderMapping>&
McpJsonRestBridgeFilterConfig::mcpParamHeaders(absl::string_view tool_name, absl::string_view host,
                                               absl::string_view path) const {
  for (const auto& key : getEndpointLookupKeys(host, path)) {
    auto it = endpoint_configs_.find(key);
    if (it != endpoint_configs_.end()) {
      auto tool_it = it->second.tool_entries.find(tool_name);
      if (tool_it != it->second.tool_entries.end()) {
        return tool_it->second.mcp_param_headers;
      }
    }
  }
  return noMcpParamHeaderMappings();
}

absl::StatusOr<envoy::extensions::filters::http::mcp_json_rest_bridge::v3::HttpRule>
McpJsonRestBridgeFilterConfig::getToolsListHttpRule(absl::string_view host,
                                                    absl::string_view path) const {
  for (const auto& key : getEndpointLookupKeys(host, path)) {
    auto it = endpoint_configs_.find(key);
    if (it != endpoint_configs_.end()) {
      if (it->second.tool_list_http_rule.has_value()) {
        return *it->second.tool_list_http_rule;
      }
    }
  }
  return absl::NotFoundError("tools_list_http_rule is not configured.");
}

std::vector<const envoy::extensions::filters::http::mcp_json_rest_bridge::v3::ToolConfig*>
McpJsonRestBridgeFilterConfig::toolListLocalTools(absl::string_view host,
                                                  absl::string_view path) const {
  std::vector<const envoy::extensions::filters::http::mcp_json_rest_bridge::v3::ToolConfig*> tools;
  absl::flat_hash_set<absl::string_view> added_tools;
  for (const auto& key : getEndpointLookupKeys(host, path)) {
    auto it = endpoint_configs_.find(key);
    if (it != endpoint_configs_.end() && it->second.tool_list_local) {
      for (const auto* tool : it->second.tools) {
        if (added_tools.insert(tool->name()).second) {
          tools.push_back(tool);
        }
      }
    }
  }
  return tools;
}

bool McpJsonRestBridgeFilterConfig::toolListLocal(absl::string_view host,
                                                  absl::string_view path) const {
  for (const auto& key : getEndpointLookupKeys(host, path)) {
    auto it = endpoint_configs_.find(key);
    if (it != endpoint_configs_.end()) {
      if (it->second.tool_list_local) {
        return true;
      }
    }
  }
  return false;
}

ToolListCacheConfig
McpJsonRestBridgeFilterConfig::toolListLocalCacheConfig(absl::string_view host,
                                                        absl::string_view path) const {
  for (const auto& key : getEndpointLookupKeys(host, path)) {
    auto it = endpoint_configs_.find(key);
    if (it != endpoint_configs_.end() && it->second.tool_list_local &&
        it->second.tool_list_cache_config.has_value()) {
      return *it->second.tool_list_cache_config;
    }
  }
  return {};
}

bool McpJsonRestBridgeFilterConfig::hasEndpoint(absl::string_view host,
                                                absl::string_view path) const {
  for (const auto& key : getEndpointLookupKeys(host, path)) {
    if (endpoint_configs_.contains(key)) {
      return true;
    }
  }
  return false;
}

absl::StatusOr<std::shared_ptr<McpJsonRestBridgePerRouteConfig>>
McpJsonRestBridgePerRouteConfig::create(
    const envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute&
        proto_config) {
  // use new/shared_ptr() instead of make_shared() because constructor is private
  std::shared_ptr<McpJsonRestBridgePerRouteConfig> config(
      new McpJsonRestBridgePerRouteConfig(proto_config));
  auto status = config->initialize();
  if (!status.ok()) {
    return status;
  }
  return config;
}

McpJsonRestBridgePerRouteConfig::McpJsonRestBridgePerRouteConfig(
    const envoy::extensions::filters::http::mcp_json_rest_bridge::v3::McpJsonRestBridgePerRoute&
        proto_config)
    : proto_config_(proto_config),
      reject_duplicate_keys_(PROTOBUF_GET_OPTIONAL_WRAPPED(proto_config_, reject_duplicate_keys)) {}

absl::Status McpJsonRestBridgePerRouteConfig::initialize() {
  if (proto_config_.tool_config().empty()) {
    EndpointKey key{"", "/mcp"};
    endpoint_configs_.try_emplace(key, EndpointConfig());
  } else {
    for (const auto& tool_config : proto_config_.tool_config()) {
      std::string host = tool_config.default_server_info().host();
      std::string path = tool_config.default_server_info().path();
      if (host.empty() && path.empty()) {
        path = "/mcp";
      }
      EndpointKey key{host, path};
      auto [it, inserted] = endpoint_configs_.try_emplace(key, EndpointConfig());
      if (!inserted) {
        return absl::InvalidArgumentError(
            fmt::format("Duplicate endpoint config for host/path: {}, {}", host, path));
      }
      EndpointConfig& endpoint_config = it->second;
      for (const auto& tool : tool_config.tools()) {
        absl::StatusOr<std::vector<McpParamHeaderMapping>> mcp_param_headers =
            buildMcpParamHeaderMappings(tool);
        if (!mcp_param_headers.ok()) {
          return mcp_param_headers.status();
        }
        if (!endpoint_config.tool_entries
                 .try_emplace(tool.name(),
                              ToolEntry{tool.http_rule(), tool.text_content_streaming_enabled(),
                                        &tool, *std::move(mcp_param_headers)})
                 .second) {
          return absl::InvalidArgumentError(
              fmt::format("Duplicate tool name: {} (host/path: {}, {})", tool.name(), host, path));
        }
        endpoint_config.tools.push_back(&tool);
      }
      if (tool_config.has_tool_list_http_rule()) {
        const auto& rule = tool_config.tool_list_http_rule();
        if (rule.get().empty() || !rule.put().empty() || !rule.post().empty() ||
            !rule.delete_().empty() || !rule.patch().empty() || !rule.body().empty()) {
          return absl::InvalidArgumentError(
              "tool_list_http_rule must be a GET request with an empty body");
        }
        endpoint_config.tool_list_http_rule = rule;
      }
      if (tool_config.has_tool_list_local()) {
        absl::StatusOr<std::optional<ToolListCacheConfig>> cache_config =
            parseToolListCacheConfig(tool_config.tool_list_local());
        if (!cache_config.ok()) {
          return cache_config.status();
        }
        endpoint_config.tool_list_local = true;
        endpoint_config.tool_list_cache_config = *cache_config;
      }
    }
  }
  ENVOY_LOG(debug, "Received MCP JSON REST Bridge per-route config: {}",
            proto_config_.DebugString());
  return absl::OkStatus();
}

absl::StatusOr<envoy::extensions::filters::http::mcp_json_rest_bridge::v3::HttpRule>
McpJsonRestBridgePerRouteConfig::getHttpRule(absl::string_view tool_name, absl::string_view host,
                                             absl::string_view path) const {
  for (const auto& key : getEndpointLookupKeys(host, path)) {
    auto it = endpoint_configs_.find(key);
    if (it != endpoint_configs_.end()) {
      auto tool_it = it->second.tool_entries.find(tool_name);
      if (tool_it != it->second.tool_entries.end()) {
        return tool_it->second.http_rule;
      }
    }
  }
  return absl::InvalidArgumentError(
      fmt::format("Failed to find http rule for tool_name: {}", tool_name));
}

bool McpJsonRestBridgePerRouteConfig::textContentStreamingEnabled(absl::string_view tool_name,
                                                                  absl::string_view host,
                                                                  absl::string_view path) const {
  for (const auto& key : getEndpointLookupKeys(host, path)) {
    auto it = endpoint_configs_.find(key);
    if (it != endpoint_configs_.end()) {
      auto tool_it = it->second.tool_entries.find(tool_name);
      if (tool_it != it->second.tool_entries.end()) {
        return tool_it->second.text_content_streaming_enabled;
      }
    }
  }
  return false;
}

const std::vector<McpParamHeaderMapping>& McpJsonRestBridgePerRouteConfig::mcpParamHeaders(
    absl::string_view tool_name, absl::string_view host, absl::string_view path) const {
  for (const auto& key : getEndpointLookupKeys(host, path)) {
    auto it = endpoint_configs_.find(key);
    if (it != endpoint_configs_.end()) {
      auto tool_it = it->second.tool_entries.find(tool_name);
      if (tool_it != it->second.tool_entries.end()) {
        return tool_it->second.mcp_param_headers;
      }
    }
  }
  return noMcpParamHeaderMappings();
}

absl::StatusOr<envoy::extensions::filters::http::mcp_json_rest_bridge::v3::HttpRule>
McpJsonRestBridgePerRouteConfig::getToolsListHttpRule(absl::string_view host,
                                                      absl::string_view path) const {
  for (const auto& key : getEndpointLookupKeys(host, path)) {
    auto it = endpoint_configs_.find(key);
    if (it != endpoint_configs_.end()) {
      if (it->second.tool_list_http_rule.has_value()) {
        return *it->second.tool_list_http_rule;
      }
    }
  }
  return absl::NotFoundError("tools_list_http_rule is not configured.");
}

std::vector<const envoy::extensions::filters::http::mcp_json_rest_bridge::v3::ToolConfig*>
McpJsonRestBridgePerRouteConfig::toolListLocalTools(absl::string_view host,
                                                    absl::string_view path) const {
  std::vector<const envoy::extensions::filters::http::mcp_json_rest_bridge::v3::ToolConfig*> tools;
  absl::flat_hash_set<absl::string_view> added_tools;
  for (const auto& key : getEndpointLookupKeys(host, path)) {
    auto it = endpoint_configs_.find(key);
    if (it != endpoint_configs_.end() && it->second.tool_list_local) {
      for (const auto* tool : it->second.tools) {
        if (added_tools.insert(tool->name()).second) {
          tools.push_back(tool);
        }
      }
    }
  }
  return tools;
}

bool McpJsonRestBridgePerRouteConfig::toolListLocal(absl::string_view host,
                                                    absl::string_view path) const {
  for (const auto& key : getEndpointLookupKeys(host, path)) {
    auto it = endpoint_configs_.find(key);
    if (it != endpoint_configs_.end()) {
      if (it->second.tool_list_local) {
        return true;
      }
    }
  }
  return false;
}

ToolListCacheConfig
McpJsonRestBridgePerRouteConfig::toolListLocalCacheConfig(absl::string_view host,
                                                          absl::string_view path) const {
  for (const auto& key : getEndpointLookupKeys(host, path)) {
    auto it = endpoint_configs_.find(key);
    if (it != endpoint_configs_.end() && it->second.tool_list_local &&
        it->second.tool_list_cache_config.has_value()) {
      return *it->second.tool_list_cache_config;
    }
  }
  return {};
}

bool McpJsonRestBridgePerRouteConfig::hasEndpoint(absl::string_view host,
                                                  absl::string_view path) const {
  for (const auto& key : getEndpointLookupKeys(host, path)) {
    if (endpoint_configs_.contains(key)) {
      return true;
    }
  }
  return false;
}

Http::FilterHeadersStatus
McpJsonRestBridgeFilter::decodeHeaders(Http::RequestHeaderMap& request_headers, bool end_stream) {
  absl::string_view path = request_headers.getPathValue();
  auto query_idx = path.find('?');
  if (query_idx != absl::string_view::npos) {
    path = path.substr(0, query_idx);
  }

  std::string server_name =
      std::string(Http::Utility::parseAuthority(request_headers.getHostValue()).host_);

  const auto* per_route_config =
      Http::Utility::resolveMostSpecificPerFilterConfig<McpJsonRestBridgePerRouteConfig>(
          decoder_callbacks_);
  if (config_->perRouteOnly() && per_route_config == nullptr) {
    mcp_operation_ = McpOperation::Unspecified;
    return Http::FilterHeadersStatus::Continue;
  }

  bool has_endpoint = false;
  if (per_route_config != nullptr) {
    has_endpoint = per_route_config->hasEndpoint(server_name, path);
  } else {
    has_endpoint = config_->hasEndpoint(server_name, path);
  }

  if (!has_endpoint) {
    mcp_operation_ = McpOperation::Unspecified;
    return Http::FilterHeadersStatus::Continue;
  }

  path_ = std::string(path);
  mcp_operation_ = McpOperation::Undecided;
  server_name_ = std::move(server_name);

  if (request_headers.getMethodValue() != Http::Headers::get().MethodValues.Post) {
    ENVOY_STREAM_LOG(warn, "Only POST method is supported for MCP. Received: {}",
                     *decoder_callbacks_, request_headers.getMethodValue());
    sendErrorResponse(
        Http::Code::MethodNotAllowed, BridgeStatus::HttpRequestMethodNotPost,
        "HTTP Method Not Allowed",
        [](Http::ResponseHeaderMap& response_headers) {
          response_headers.addCopy(Http::LowerCaseString("allow"),
                                   Http::Headers::get().MethodValues.Post);
        },
        "", json::object(), Grpc::Status::WellKnownGrpcStatus::InvalidArgument);
    return Http::FilterHeadersStatus::StopIteration;
  }

  if (!Filters::Common::Mcp::isValidMcpPostContentType(request_headers)) {
    ENVOY_STREAM_LOG(warn, "Unsupported Content-Type for MCP POST request. Received: {}",
                     *decoder_callbacks_, request_headers.getContentTypeValue());
    sendErrorResponse(Http::Code::UnsupportedMediaType,
                      BridgeStatus::HttpRequestUnsupportedMediaType,
                      "Unsupported Media Type: Content-Type must be application/json", nullptr, "",
                      json::object(), Grpc::Status::WellKnownGrpcStatus::InvalidArgument);
    return Http::FilterHeadersStatus::StopIteration;
  }

  if (!Filters::Common::Mcp::isValidMcpPostAccept(request_headers)) {
    ENVOY_STREAM_LOG(warn, "Missing or unsupported Accept header for MCP POST request.",
                     *decoder_callbacks_);
    sendErrorResponse(
        Http::Code::NotAcceptable, BridgeStatus::HttpRequestNotAcceptable,
        "Not Acceptable: Accept header must include application/json and text/event-stream",
        nullptr, "", json::object(), Grpc::Status::WellKnownGrpcStatus::InvalidArgument);
    return Http::FilterHeadersStatus::StopIteration;
  }

  if (end_stream) {
    sendErrorResponse(Http::Code::BadRequest, BridgeStatus::RequestFailedToParseJsonRpc,
                      generateErrorJsonResponse(-32700, "JSON parse error").dump());
    return Http::FilterHeadersStatus::StopIteration;
  }

  return Http::FilterHeadersStatus::StopIteration;
}

Http::FilterDataStatus McpJsonRestBridgeFilter::decodeData(Buffer::Instance& data,
                                                           bool end_stream) {
  if (mcp_operation_ == McpOperation::Unspecified) {
    return Http::FilterDataStatus::Continue;
  }

  const auto* per_route_config =
      Http::Utility::resolveMostSpecificPerFilterConfig<McpJsonRestBridgePerRouteConfig>(
          decoder_callbacks_);

  const uint32_t max_request_body_size = config_->maxRequestBodySize();
  if (max_request_body_size > 0 &&
      (request_body_.length() + data.length()) > max_request_body_size) {
    ENVOY_STREAM_LOG(error, "Request body exceeds limit. Size: {}, Limit: {}", *decoder_callbacks_,
                     request_body_.length() + data.length(), max_request_body_size);
    sendErrorResponse(Http::Code::PayloadTooLarge, BridgeStatus::RequestTooLarge,
                      generateErrorJsonResponse(-32000, "Request body too large").dump());
    return Http::FilterDataStatus::StopIterationNoBuffer;
  }

  request_body_.move(data);

  if (!end_stream) {
    return Http::FilterDataStatus::StopIterationNoBuffer;
  }

  const size_t total_size = request_body_.length();
  const absl::string_view body_view(static_cast<const char*>(request_body_.linearize(total_size)),
                                    total_size);
  const bool reject_duplicate_keys =
      (per_route_config != nullptr && per_route_config->rejectDuplicateKeys().has_value())
          ? *per_route_config->rejectDuplicateKeys()
          : config_->rejectDuplicateKeys();

  json request_body_json;
  if (reject_duplicate_keys) {
    JsonParseResult parse_result = parseJsonRejectingDuplicateKeys(body_view);
    if (parse_result.has_duplicate_key) {
      ENVOY_STREAM_LOG(debug, "Duplicate JSON key detected in JSON-RPC request body.",
                       *decoder_callbacks_);
      sendErrorResponse(Http::Code::BadRequest, BridgeStatus::RequestDuplicateJsonKeys,
                        generateErrorJsonResponse(-32700, "Duplicate JSON key").dump());
      return Http::FilterDataStatus::StopIterationNoBuffer;
    }
    request_body_json = std::move(parse_result.value);
  } else {
    request_body_json = json::parse(body_view.begin(), body_view.end(),
                                    /*parser_callback_t=*/nullptr, /*allow_exceptions=*/false);
  }

  if (request_body_json.is_discarded()) {
    ENVOY_STREAM_LOG(error, "Failed to parse JSON-RPC request body.", *decoder_callbacks_);
    sendErrorResponse(Http::Code::BadRequest, BridgeStatus::RequestFailedToParseJsonRpc,
                      generateErrorJsonResponse(-32700, "JSON parse error").dump());
    return Http::FilterDataStatus::StopIterationNoBuffer;
  }

  handleMcpMethod(request_body_json, decoder_callbacks_->requestHeaders(), per_route_config);
  data.add(request_body_str_);
  request_body_str_.clear();

  if (mcp_operation_ == McpOperation::Initialization ||
      mcp_operation_ == McpOperation::InitializationAck ||
      mcp_operation_ == McpOperation::OperationFailed ||
      mcp_operation_ == McpOperation::ServerDiscover ||
      mcp_operation_ == McpOperation::ToolsListLocal) {
    // sendLocalReply/encodeHeaders was called in handleMcpMethod for these operations.
    return Http::FilterDataStatus::StopIterationNoBuffer;
  }

  return Http::FilterDataStatus::Continue;
}

Http::FilterHeadersStatus
McpJsonRestBridgeFilter::encodeHeaders(Http::ResponseHeaderMap& response_headers, bool end_stream) {
  switch (mcp_operation_) {
  case McpOperation::Unspecified:
  case McpOperation::Undecided:
  case McpOperation::Initialization:
  // The response for InitializedNotification is empty body so we don't need
  // to modify the response headers.
  case McpOperation::InitializationAck:
  // ServerDiscover sends a local reply, so the headers are already correct.
  case McpOperation::ServerDiscover:
  // ToolsListLocal sends a local reply, so the headers are already correct.
  case McpOperation::ToolsListLocal:
    return Http::FilterHeadersStatus::Continue;
  // Local error replies with a body are wrapped into JSON-RPC envelopes in encodeData().
  // Headers-only replies have no body to wrap, so pass them through without rewriting headers,
  // adding an empty body, or overwriting request-failure metadata.
  case McpOperation::OperationFailed:
    return end_stream ? Http::FilterHeadersStatus::Continue
                      : Http::FilterHeadersStatus::StopIteration;
  case McpOperation::ToolsList:
  case McpOperation::ToolsCall:
    break;
  }

  const int response_code = getResponseCode(response_headers);
  const bool is_error = response_code >= static_cast<int>(Http::Code::BadRequest);
  if (end_stream) {
    // Backend returned a headers-only response (e.g., 204 No Content). Synthesize a JSON-RPC
    // response body so MCP clients don't hang waiting for a body that will never arrive.
    std::string synthetic;
    if (mcp_operation_ == McpOperation::ToolsCall) {
      json response =
          translateJsonRestResponseToJsonRpc("", *session_id_, is_error, is_stateless_request_);

      synthetic = response.dump();
      setResponseMetadata(is_error ? BridgeStatus::ResponseHttpStatusError : BridgeStatus::Ok,
                          response_code);
    } else {
      ASSERT(mcp_operation_ == McpOperation::ToolsList);
      // headers-only means no tools list is available; return a server error.
      json ret = {
          {McpConstants::JSONRPC_FIELD, McpConstants::JSONRPC_VERSION},
          {McpConstants::ID_FIELD, *session_id_},
          {McpConstants::ERROR_FIELD, generateErrorJsonResponse(-32000, "Server error")},
      };
      synthetic = ret.dump();
      setResponseMetadata(is_error ? BridgeStatus::ResponseHttpStatusError
                                   : BridgeStatus::ResponseFailedToParseJsonRpc,
                          response_code);
    }
    // Overwrite response code to 200 OK unless it is 401 or 403. Non-200 responses
    // cause MCP clients to fail at the transport layer. 401 and 403 are preserved
    // as required by the MCP auth spec to drive OAuth handshake and step-up scope flows:
    // https://modelcontextprotocol.io/specification/2025-11-25/basic/authorization#error-handling
    // Note on 400 Bad Request: While the MCP authorization spec also includes HTTP 400 for
    // certain authorization errors, we assume authorization checks (e.g., OAuth token
    // validation) occur in filters before MCP transcoding, so any 400 error from the REST
    // backend is assumed to be an API error and is transformed into a standard JSON-RPC error.
    if (response_code != static_cast<int>(Http::Code::Unauthorized) &&
        response_code != static_cast<int>(Http::Code::Forbidden)) {
      response_headers.setStatus(enumToInt(Http::Code::OK));
    }
    response_headers.setContentType(Http::Headers::get().ContentTypeValues.Json);
    response_headers.setContentLength(synthetic.size());
    Buffer::OwnedImpl body_buffer(synthetic);
    encoder_callbacks_->addEncodedData(body_buffer, false);
    return Http::FilterHeadersStatus::Continue;
  }

  // Streaming mode: pre-build the JSON-RPC prefix/suffix, strip Content-Length
  // (final size is unknown), and let the headers flow through immediately so
  // the client can start receiving data without waiting for the full body.
  if (mcp_operation_ == McpOperation::ToolsCall && text_content_streaming_enabled_) {
    is_sse_response_ = isSseContentType(response_headers.getContentTypeValue());
    setResponseMetadata(is_error ? BridgeStatus::ResponseHttpStatusError : BridgeStatus::Ok,
                        response_code);
    // Overwrite response code to 200 OK unless it is 401 or 403. Non-200 responses
    // cause MCP clients to fail at the transport layer. 401 and 403 are preserved
    // as required by the MCP auth spec to drive OAuth handshake and step-up scope flows:
    // https://modelcontextprotocol.io/specification/2025-11-25/basic/authorization#error-handling
    // Note on 400 Bad Request: While the MCP authorization spec also includes HTTP 400 for
    // certain authorization errors, we assume authorization checks (e.g., OAuth token
    // validation) occur in filters before MCP transcoding, so any 400 error from the REST
    // backend is assumed to be an API error and is transformed into a standard JSON-RPC error.
    if (response_code != static_cast<int>(Http::Code::Unauthorized) &&
        response_code != static_cast<int>(Http::Code::Forbidden)) {
      response_headers.setStatus(enumToInt(Http::Code::OK));
    }
    buildStreamingPrefixAndSuffix(is_error);
    response_headers.removeContentLength();
    response_headers.setContentType(Http::Headers::get().ContentTypeValues.Json);
    return Http::FilterHeadersStatus::Continue;
  }

  return Http::FilterHeadersStatus::StopIteration;
}

Http::FilterDataStatus McpJsonRestBridgeFilter::encodeData(Buffer::Instance& data,
                                                           bool end_stream) {
  // No need to encode the response body for Initialization and InitializationAck. ToolsListLocal,
  // ServerDiscover, and Undecided (e.g. local replies before body decoding) are local responses,
  // and the response body is already encoded.
  if (mcp_operation_ == McpOperation::Unspecified || mcp_operation_ == McpOperation::Undecided ||
      mcp_operation_ == McpOperation::Initialization ||
      mcp_operation_ == McpOperation::InitializationAck ||
      mcp_operation_ == McpOperation::ServerDiscover ||
      mcp_operation_ == McpOperation::ToolsListLocal) {
    return Http::FilterDataStatus::Continue;
  }

  // Streaming fast-path for tools/call: JSON-escape each chunk on-the-fly without
  // buffering the full response body.
  if (!streaming_json_prefix_.empty()) {
    return encodeStreamingData(data, end_stream);
  }

  const uint32_t max_response_body_size = config_->maxResponseBodySize();
  if (max_response_body_size > 0 &&
      (response_body_.length() + data.length()) > max_response_body_size) {
    ENVOY_STREAM_LOG(error, "Response body exceeds limit. Size: {}, Limit: {}", *encoder_callbacks_,
                     response_body_.length() + data.length(), max_response_body_size);
    json error_json = {
        {McpConstants::JSONRPC_FIELD, McpConstants::JSONRPC_VERSION},
        // If the ID is missing in the request, the ID in the response should be null.
        {McpConstants::ID_FIELD, session_id_.has_value() ? *session_id_ : json(nullptr)},
        {McpConstants::ERROR_FIELD, generateErrorJsonResponse(-32000, "Response body too large")}};
    setResponseMetadata(BridgeStatus::ResponseTooLarge,
                        getResponseCode(encoder_callbacks_->responseHeaders()));
    mcp_operation_ = McpOperation::OperationFailed;
    decoder_callbacks_->sendLocalReply(
        Http::Code::OK, error_json.dump(),
        [](Http::ResponseHeaderMap& headers) {
          headers.setContentType(Http::Headers::get().ContentTypeValues.Json);
        },
        Grpc::Status::WellKnownGrpcStatus::Internal,
        bridgeStatusToString(BridgeStatus::ResponseTooLarge));
    return Http::FilterDataStatus::StopIterationNoBuffer;
  }

  response_body_.move(data);

  if (!end_stream) {
    return Http::FilterDataStatus::StopIterationNoBuffer;
  }
  // TODO(guoyilin42): Add SSE response support for non-streaming path using the buffered body.
  encodeJsonRpcData(encoder_callbacks_->responseHeaders());
  data.add(response_body_str_);
  response_body_str_.clear();
  return Http::FilterDataStatus::Continue;
}

Http::FilterTrailersStatus McpJsonRestBridgeFilter::encodeTrailers(Http::ResponseTrailerMap&) {
  if (mcp_operation_ != McpOperation::ToolsList && mcp_operation_ != McpOperation::ToolsCall) {
    return Http::FilterTrailersStatus::Continue;
  }

  if (!streaming_json_prefix_.empty()) {
    ENVOY_STREAM_LOG(debug, "Streaming: appending suffix in encodeTrailers.", *encoder_callbacks_);
    Buffer::OwnedImpl data;
    if (is_first_streaming_chunk_) {
      data.add(streaming_json_prefix_);
      is_first_streaming_chunk_ = false;
    }
    data.add(streaming_json_suffix_);
    encoder_callbacks_->addEncodedData(data, false);
  } else {
    encodeJsonRpcData(encoder_callbacks_->responseHeaders());
    Buffer::OwnedImpl data(response_body_str_);
    response_body_str_.clear();
    encoder_callbacks_->addEncodedData(data, false);
  }

  return Http::FilterTrailersStatus::Continue;
}

void McpJsonRestBridgeFilter::buildStreamingPrefixAndSuffix(bool is_error) {
  if (is_sse_response_) {
    json ref = {
        {McpConstants::JSONRPC_FIELD, McpConstants::JSONRPC_VERSION},
        // session_id_ is guaranteed to be set because it is verified in validateJsonRpcIdAndMethod.
        {McpConstants::ID_FIELD, *session_id_},
        {McpConstants::RESULT_FIELD,
         {
             {McpConstants::CONTENT_FIELD, json::array()},
             {McpConstants::IS_ERROR_FIELD, is_error},
         }},
    };
    addCompleteResultTypeIfStateless(ref, is_stateless_request_);
    std::string ref_json = ref.dump();
    std::string marker = absl::StrCat("\"", McpConstants::CONTENT_FIELD, "\":[]");
    size_t pos = ref_json.rfind(marker);
    if (pos == std::string::npos) {
      IS_ENVOY_BUG("JSON-RPC streaming marker not found in serialized envelope");
      return;
    }
    streaming_json_prefix_ = ref_json.substr(0, pos + marker.size() - 1);
    streaming_json_suffix_ = ref_json.substr(pos + marker.size() - 1);
    return;
  }

  // Build a reference JSON-RPC envelope with an empty text placeholder.
  json ref = {
      {McpConstants::JSONRPC_FIELD, McpConstants::JSONRPC_VERSION},
      // session_id_ is guaranteed to be set because it is verified in validateJsonRpcIdAndMethod.
      {McpConstants::ID_FIELD, *session_id_},
      {McpConstants::RESULT_FIELD,
       {
           {McpConstants::CONTENT_FIELD,
            json::array({{{McpConstants::TYPE_FIELD, McpConstants::TEXT_FIELD},
                          {McpConstants::TEXT_FIELD, ""}}})},
           {McpConstants::IS_ERROR_FIELD, is_error},
       }},
  };
  addCompleteResultTypeIfStateless(ref, is_stateless_request_);
  std::string ref_json = ref.dump();

  // Locate the empty-string placeholder for the text value: `"text":""`.
  std::string marker = absl::StrCat("\"", McpConstants::TEXT_FIELD, "\":\"\"");
  size_t pos = ref_json.rfind(marker);
  if (pos == std::string::npos) {
    IS_ENVOY_BUG("JSON-RPC streaming marker not found in serialized envelope");
    return;
  }
  streaming_json_prefix_ = ref_json.substr(0, pos + marker.size() - 1);
  streaming_json_suffix_ = ref_json.substr(pos + marker.size() - 1);
}

// Send a local reply for a tools/list call. Construct the response body directly instead of
// building a JSON object, to minimize copying.
void McpJsonRestBridgeFilter::serveToolsListLocal(
    const nlohmann::json& json_rpc,
    const std::vector<
        const envoy::extensions::filters::http::mcp_json_rest_bridge::v3::ToolConfig*>& tools,
    const ToolListCacheConfig& cache_config) {
  std::string request_id_json = "null";
  if (json_rpc.contains("id")) {
    request_id_json = json_rpc["id"].dump();
  } else {
    ASSERT(false, "serveToolsListLocal requires an RPC ID");
  }

  std::vector<std::unique_ptr<std::string>> owned_response_fragments;
  std::vector<absl::string_view> response_fragments;

  response_fragments.emplace_back("{\"jsonrpc\":\"2.0\",\"id\":");
  response_fragments.emplace_back(request_id_json);

  if (is_stateless_request_) {
    response_fragments.emplace_back(
        *owned_response_fragments.emplace_back(std::make_unique<std::string>(absl::StrCat(
            ",\"result\":{\"cacheScope\":\"", cache_config.scope,
            "\",\"ttlMs\":", cache_config.ttl_ms, ",\"resultType\":\"complete\",\"tools\":["))));
  } else {
    response_fragments.emplace_back(",\"result\":{\"tools\":[");
  }

  bool first_tool = true;
  for (const auto* tool : tools) {
    if (!first_tool) {
      response_fragments.emplace_back(",");
    }
    first_tool = false;

    response_fragments.emplace_back("{\"name\":");
    response_fragments.emplace_back(*owned_response_fragments.emplace_back(
        std::make_unique<std::string>(nlohmann::json(tool->name()).dump())));

    if (!tool->tool_list_config().title().empty()) {
      response_fragments.emplace_back(",\"title\":");
      response_fragments.emplace_back(*owned_response_fragments.emplace_back(
          std::make_unique<std::string>(nlohmann::json(tool->tool_list_config().title()).dump())));
    }

    if (!tool->tool_list_config().description().empty()) {
      response_fragments.emplace_back(",\"description\":");
      response_fragments.emplace_back(
          *owned_response_fragments.emplace_back(std::make_unique<std::string>(
              nlohmann::json(tool->tool_list_config().description()).dump())));
    }
    response_fragments.emplace_back(",\"inputSchema\":");

    // WARNING: assumes input_schema is trusted to be a valid JSON fragment. Does not validate.
    if (!tool->tool_list_config().input_schema().empty()) {
      response_fragments.emplace_back(tool->tool_list_config().input_schema());
    } else {
      response_fragments.emplace_back("{\"type\":\"object\"}");
    }

    response_fragments.emplace_back("}");
  }

  response_fragments.emplace_back("]}}");

  std::string response_data;
  size_t reserve_size = 0;
  for (const auto& fragment : response_fragments) {
    reserve_size += fragment.size();
  }
  response_data.reserve(reserve_size);
  for (const auto& fragment : response_fragments) {
    absl::StrAppend(&response_data, fragment);
  }

  decoder_callbacks_->sendLocalReply(
      Http::Code::OK, response_data,
      [](Http::ResponseHeaderMap& headers) {
        headers.setContentType(Http::Headers::get().ContentTypeValues.Json);
      },
      Grpc::Status::WellKnownGrpcStatus::Ok, "mcp_json_rest_bridge_tools_list");
}

absl::Status McpJsonRestBridgeFilter::validateMcpProtocolVersionHeader(
    const nlohmann::json& json_rpc, absl::string_view method,
    Http::RequestHeaderMapOptConstRef request_headers) {
  const nlohmann::json& params = json_rpc.contains(McpConstants::PARAMS_FIELD)
                                     ? json_rpc[McpConstants::PARAMS_FIELD]
                                     : json::object();
  if (!is_stateless_request_) {
    if (!validateRequestMcpVersion(method, request_headers, config_->fallbackProtocolVersion())) {
      sendErrorResponse(Http::Code::OK, BridgeStatus::RequestUnsupportedMcpVersion,
                        generateErrorJsonResponse(-32602, "Unsupported MCP version").dump(),
                        nullptr, method, params);
      return absl::InvalidArgumentError("Unsupported MCP version");
    }
    return absl::OkStatus();
  }

  if (!hasProtocolVersionMeta(json_rpc)) {
    sendErrorResponse(
        Http::Code::BadRequest, BridgeStatus::RequestMcpProtocolVersionMetaInvalid,
        generateErrorJsonResponse(McpConstants::JSONRPC_INVALID_PARAMS_ERROR_CODE,
                                  absl::StrCat("Missing or invalid params._meta field: ",
                                               McpConstants::MCP_META_PROTOCOL_VERSION_FIELD))
            .dump(),
        nullptr, method, params);
    return absl::InvalidArgumentError("Missing or invalid protocol version metadata");
  }

  const std::optional<absl::string_view> header_protocol_version =
      getRequestMcpProtocolVersionHeader(request_headers);
  const absl::string_view body_protocol_version =
      json_rpc[McpConstants::PARAMS_FIELD][McpConstants::META_FIELD]
              [McpConstants::MCP_META_PROTOCOL_VERSION_FIELD]
                  .get<absl::string_view>();

  if (!header_protocol_version.has_value() || *header_protocol_version != body_protocol_version) {
    ENVOY_STREAM_LOG(debug,
                     "MCP-Protocol-Version header '{}' does not match the JSON-RPC protocol "
                     "version '{}'.",
                     *decoder_callbacks_, header_protocol_version.value_or(""),
                     body_protocol_version);
    sendErrorResponse(
        Http::Code::BadRequest, BridgeStatus::RequestMcpHeaderMismatch,
        generateErrorJsonResponse(
            McpConstants::MCP_HEADER_MISMATCH_ERROR_CODE,
            "Header mismatch: MCP-Protocol-Version header does not match request body")
            .dump(),
        nullptr, method, params);
    return absl::InvalidArgumentError("MCP-Protocol-Version header mismatch");
  }

  if (!isStatelessMcpProtocolVersionSupported(*header_protocol_version)) {
    sendErrorResponse(Http::Code::BadRequest, BridgeStatus::RequestUnsupportedMcpVersion,
                      generateUnsupportedProtocolVersionError(*header_protocol_version).dump(),
                      nullptr, method, params);
    return absl::InvalidArgumentError("Unsupported protocol version");
  }

  return absl::OkStatus();
}

bool McpJsonRestBridgeFilter::validateClientCapabilitiesMeta(const nlohmann::json& json_rpc,
                                                             absl::string_view method) {
  const nlohmann::json& params = json_rpc[McpConstants::PARAMS_FIELD];
  const nlohmann::json& meta = params[McpConstants::META_FIELD];
  const auto client_capabilities = meta.find(McpConstants::MCP_META_CLIENT_CAPABILITIES_FIELD);
  if (client_capabilities != meta.end() && client_capabilities->is_object()) {
    return true;
  }

  const std::string error_message =
      client_capabilities == meta.end()
          ? absl::StrCat("Missing required params._meta field: ",
                         McpConstants::MCP_META_CLIENT_CAPABILITIES_FIELD)
          : absl::StrCat("Invalid params._meta field: ",
                         McpConstants::MCP_META_CLIENT_CAPABILITIES_FIELD, " must be an object");
  ENVOY_STREAM_LOG(debug, "Rejecting stateless MCP request: {}", *decoder_callbacks_,
                   error_message);
  sendErrorResponse(
      Http::Code::BadRequest, BridgeStatus::RequestMcpClientCapabilitiesInvalid,
      generateErrorJsonResponse(McpConstants::JSONRPC_INVALID_PARAMS_ERROR_CODE, error_message)
          .dump(),
      nullptr, method, params);
  return false;
}

bool McpJsonRestBridgeFilter::validateMcpMethodHeader(
    const nlohmann::json& json_rpc, absl::string_view method,
    Http::RequestHeaderMapOptRef request_headers) {
  const std::optional<absl::string_view> header_method = getRequestMcpMethodHeader(request_headers);
  if (header_method.has_value() && *header_method == method) {
    return true;
  }

  ENVOY_STREAM_LOG(debug, "Mcp-Method header '{}' does not match the JSON-RPC method '{}'.",
                   *decoder_callbacks_, header_method.value_or(""), method);
  sendErrorResponse(
      Http::Code::BadRequest, BridgeStatus::RequestMcpHeaderMismatch,
      generateErrorJsonResponse(McpConstants::MCP_HEADER_MISMATCH_ERROR_CODE,
                                "Mcp-Method header does not match the request body method")
          .dump(),
      nullptr, method,
      json_rpc.contains(McpConstants::PARAMS_FIELD) ? json_rpc[McpConstants::PARAMS_FIELD]
                                                    : json::object());
  return false;
}

bool McpJsonRestBridgeFilter::validateMcpNameHeader(const nlohmann::json& json_rpc,
                                                    absl::string_view method,
                                                    Http::RequestHeaderMapOptRef request_headers) {
  const std::optional<absl::string_view> raw_header_name = getRequestMcpNameHeader(request_headers);
  const std::optional<absl::string_view> body_name = getJsonRpcParamsName(json_rpc);

  const std::optional<std::string> header_name =
      raw_header_name.has_value() ? decodeMcpHeaderValue(*raw_header_name) : std::nullopt;

  if (header_name.has_value() && body_name.has_value() && *header_name == *body_name) {
    return true;
  }

  ENVOY_STREAM_LOG(debug, "Mcp-Name header '{}' does not match the JSON-RPC params.name '{}'.",
                   *decoder_callbacks_, raw_header_name.value_or(""), body_name.value_or(""));
  sendErrorResponse(
      Http::Code::BadRequest, BridgeStatus::RequestMcpHeaderMismatch,
      generateErrorJsonResponse(McpConstants::MCP_HEADER_MISMATCH_ERROR_CODE,
                                "Mcp-Name header does not match the request body params.name")
          .dump(),
      nullptr, method,
      json_rpc.contains(McpConstants::PARAMS_FIELD) ? json_rpc[McpConstants::PARAMS_FIELD]
                                                    : json::object());
  return false;
}

bool McpJsonRestBridgeFilter::validateMcpParamHeaders(
    const std::vector<McpParamHeaderMapping>& mappings, const nlohmann::json& arguments,
    const nlohmann::json& params, Http::RequestHeaderMapOptRef request_headers) {
  for (const McpParamHeaderMapping& mapping : mappings) {
    const json* argument = findMcpParamArgument(arguments, mapping.property_path);
    const McpRequestHeader header = getRequestMcpParamHeader(request_headers, mapping);
    if (mcpParamHeaderMatches(mapping.type, argument, header)) {
      continue;
    }

    ENVOY_STREAM_LOG(debug,
                     "{} header does not match the tools/call arguments (header present: {}, "
                     "header repeated: {}, argument present: {}).",
                     *decoder_callbacks_, mapping.header_name.get(),
                     header.state != McpRequestHeader::State::Missing,
                     header.state == McpRequestHeader::State::Duplicate, argument != nullptr);
    sendErrorResponse(
        Http::Code::BadRequest, BridgeStatus::RequestMcpHeaderMismatch,
        generateErrorJsonResponse(McpConstants::MCP_HEADER_MISMATCH_ERROR_CODE,
                                  absl::StrCat(mapping.header_name.get(),
                                               " header does not match the request body arguments"))
            .dump(),
        nullptr, McpConstants::Methods::TOOLS_CALL, params);
    return false;
  }
  return true;
}

void McpJsonRestBridgeFilter::handleMcpMethod(
    const nlohmann::json& json_rpc, Http::RequestHeaderMapOptRef request_headers,
    const McpJsonRestBridgePerRouteConfig* per_route_config) {
  ENVOY_STREAM_LOG(debug, "Handling MCP JSON-RPC: {}", *decoder_callbacks_, json_rpc.dump());
  if (!validateJsonRpcIdAndMethod(json_rpc).ok()) {
    return;
  }

  is_stateless_request_ =
      isStatelessProtocolRequest(json_rpc, getRequestMcpProtocolVersionHeader(request_headers),
                                 config_->maxSupportedProtocolVersion());

  std::string method = json_rpc[McpConstants::METHOD_FIELD];

  if (!validateMcpProtocolVersionHeader(json_rpc, method, request_headers).ok()) {
    return;
  }

  if (is_stateless_request_ && !validateMcpMethodHeader(json_rpc, method, request_headers)) {
    return;
  }

  if (is_stateless_request_ && method == McpConstants::Methods::TOOLS_CALL &&
      !validateMcpNameHeader(json_rpc, method, request_headers)) {
    return;
  }

  if (is_stateless_request_ && !validateClientCapabilitiesMeta(json_rpc, method)) {
    return;
  }

  if (method == McpConstants::Methods::TOOLS_LIST) {
    std::vector<const envoy::extensions::filters::http::mcp_json_rest_bridge::v3::ToolConfig*>
        tool_list_local_tools = (per_route_config == nullptr)
                                    ? config_->toolListLocalTools(server_name_, path_)
                                    : per_route_config->toolListLocalTools(server_name_, path_);
    absl::StatusOr<envoy::extensions::filters::http::mcp_json_rest_bridge::v3::HttpRule> http_rule =
        (per_route_config == nullptr) ? config_->getToolsListHttpRule(server_name_, path_)
                                      : per_route_config->getToolsListHttpRule(server_name_, path_);
    if (http_rule.ok() && !http_rule->get().empty()) {
      mcp_operation_ = McpOperation::ToolsList;
      // We don't support pagination for the tools/list request for now.
      if (request_headers.has_value()) {
        request_headers->setPath(http_rule->get());
        request_headers->setMethod(Http::Headers::get().MethodValues.Get);
        request_headers->removeTransferEncoding();
        request_headers->removeContentLength();
        request_headers->removeContentType();
        // Set AcceptEncoding to "identity" to prevent server encoding the response.
        request_headers->setCopy(Http::CustomHeaders::get().AcceptEncoding,
                                 Http::CustomHeaders::get().AcceptEncodingValues.Identity);
      }

      if (config_->clearRouteCache() && decoder_callbacks_->downstreamCallbacks().has_value()) {
        decoder_callbacks_->downstreamCallbacks()->clearRouteCache();
      }
      setParsingMetadata(method, json_rpc.contains(McpConstants::PARAMS_FIELD)
                                     ? json_rpc[McpConstants::PARAMS_FIELD]
                                     : json::object());
      return;
    } else {
      bool tool_list_local = (per_route_config == nullptr)
                                 ? config_->toolListLocal(server_name_, path_)
                                 : per_route_config->toolListLocal(server_name_, path_);
      if (tool_list_local) {
        mcp_operation_ = McpOperation::ToolsListLocal;
        const ToolListCacheConfig cache_config =
            (per_route_config == nullptr)
                ? config_->toolListLocalCacheConfig(server_name_, path_)
                : per_route_config->toolListLocalCacheConfig(server_name_, path_);
        serveToolsListLocal(json_rpc, tool_list_local_tools, cache_config);
        setParsingMetadata(method, json_rpc.contains(McpConstants::PARAMS_FIELD)
                                       ? json_rpc[McpConstants::PARAMS_FIELD]
                                       : json::object());
        return;
      } else {
        // TODO(guoyilin42): Handle this more elegantly to avoid an unnecessary copy here. This can
        // be addressed later when the JSON parser is updated.
        mcp_operation_ = McpOperation::Unspecified;
        request_body_str_ = json_rpc.dump();
        status_ = BridgeStatus::InternalToolsListPassthrough;
        setParsingMetadata(method, json_rpc.contains(McpConstants::PARAMS_FIELD)
                                       ? json_rpc[McpConstants::PARAMS_FIELD]
                                       : json::object());
      }
    }

  } else if (method == McpConstants::Methods::INITIALIZE && !is_stateless_request_) {
    mcp_operation_ = McpOperation::Initialization;
    if (json_rpc.contains(McpConstants::PARAMS_FIELD) &&
        json_rpc[McpConstants::PARAMS_FIELD].contains(McpConstants::PROTOCOL_VERSION_FIELD) &&
        json_rpc[McpConstants::PARAMS_FIELD][McpConstants::PROTOCOL_VERSION_FIELD].is_string()) {
      setParsingMetadata(method, json_rpc.contains(McpConstants::PARAMS_FIELD)
                                     ? json_rpc[McpConstants::PARAMS_FIELD]
                                     : json::object());
      decoder_callbacks_->sendLocalReply(
          Http::Code::OK,
          generateInitializeResponse(
              *session_id_, server_name_,
              json_rpc[McpConstants::PARAMS_FIELD][McpConstants::PROTOCOL_VERSION_FIELD]
                  .get<std::string>())
              .dump(),
          [](Http::ResponseHeaderMap& headers) {
            headers.setContentType(Http::Headers::get().ContentTypeValues.Json);
          },
          Grpc::Status::WellKnownGrpcStatus::Ok, "mcp_json_rest_bridge_filter_initialize");
      return;
    }
    sendErrorResponse(
        Http::Code::OK, BridgeStatus::RequestInitializeNotValid,
        generateErrorJsonResponse(-32602, "Missing valid protocolVersion in initialize "
                                          "request")
            .dump(),
        nullptr, method,
        json_rpc.contains(McpConstants::PARAMS_FIELD) ? json_rpc[McpConstants::PARAMS_FIELD]
                                                      : json::object());

  } else if (method == McpConstants::Methods::NOTIFICATION_INITIALIZED && is_notification_ &&
             !is_stateless_request_) {
    mcp_operation_ = McpOperation::InitializationAck;
    setParsingMetadata(method, json_rpc.contains(McpConstants::PARAMS_FIELD)
                                   ? json_rpc[McpConstants::PARAMS_FIELD]
                                   : json::object());
    decoder_callbacks_->sendLocalReply(Http::Code::Accepted, "", nullptr,
                                       Grpc::Status::WellKnownGrpcStatus::Ok,
                                       "mcp_json_rest_bridge_filter_initialize_ack");
  } else if (method == McpConstants::Methods::TOOLS_CALL) {
    mcp_operation_ = McpOperation::ToolsCall;
    if (config_->traceContextExtraction() && request_headers.has_value()) {
      ENVOY_STREAM_LOG(debug, "Trace context extraction is enabled for tools/call method.",
                       *decoder_callbacks_);
      McpTraceContext trace_context(json_rpc);
      setTraceContextHeaders(*request_headers, trace_context);
    }
    mapMcpToolToApiBackend(json_rpc, per_route_config);
  } else if (method == McpConstants::Methods::SERVER_DISCOVER && is_stateless_request_) {
    mcp_operation_ = McpOperation::ServerDiscover;
    setParsingMetadata(method, json_rpc.contains(McpConstants::PARAMS_FIELD)
                                   ? json_rpc[McpConstants::PARAMS_FIELD]
                                   : json::object());
    decoder_callbacks_->sendLocalReply(
        Http::Code::OK,
        generateServerDiscoverResponse(*session_id_, server_name_,
                                       config_->serverDiscoveryCacheTtlMs(),
                                       config_->serverDiscoveryCacheScope())
            .dump(),
        [](Http::ResponseHeaderMap& headers) {
          headers.setContentType(Http::Headers::get().ContentTypeValues.Json);
        },
        Grpc::Status::WellKnownGrpcStatus::Ok, "mcp_json_rest_bridge_filter_server_discover");
  } else {
    // MCP 2026-07-28 Streamable HTTP requires 404 Not Found together with -32601 (Method not found)
    // for methods the server does not implement. Legacy (2025-11-25 and earlier) requests keep
    // 200 OK; see sendErrorResponse().
    const Http::Code response_code = is_stateless_request_ ? Http::Code::NotFound : Http::Code::OK;
    sendErrorResponse(
        response_code, BridgeStatus::RequestMcpMethodNotSupported,
        generateErrorJsonResponse(-32601, absl::StrCat("MCP method ", method, " is not supported"))
            .dump(),
        nullptr, method,
        json_rpc.contains(McpConstants::PARAMS_FIELD) ? json_rpc[McpConstants::PARAMS_FIELD]
                                                      : json::object());
    return;
  }
}

void McpJsonRestBridgeFilter::encodeJsonRpcData(Http::ResponseHeaderMapOptRef response_headers) {
  const size_t total_size = response_body_.length();
  const char* json_ptr = static_cast<const char*>(response_body_.linearize(total_size));
  ENVOY_STREAM_LOG(debug, "Encoding Json-RPC data from response body: {}", *encoder_callbacks_,
                   absl::string_view(json_ptr, total_size));
  switch (mcp_operation_) {
  case McpOperation::ToolsList: {
    json tools = json::parse(json_ptr, json_ptr + total_size, /*parser_callback_t=*/nullptr,
                             /*allow_exceptions=*/false);
    if (tools.is_discarded() ||
        getResponseCode(response_headers) >= static_cast<int>(Http::Code::BadRequest)) {
      ENVOY_STREAM_LOG(error, "Tool list response is invalid or has error status code.",
                       *encoder_callbacks_);
      json ret = {
          {McpConstants::JSONRPC_FIELD, McpConstants::JSONRPC_VERSION},
          {McpConstants::ID_FIELD, *session_id_},
          {McpConstants::ERROR_FIELD, generateErrorJsonResponse(-32000, "Server error")},
      };
      response_body_str_ = ret.dump();
      setResponseMetadata(getResponseCode(response_headers) >=
                                  static_cast<int>(Http::Code::BadRequest)
                              ? BridgeStatus::ResponseHttpStatusError
                              : BridgeStatus::ResponseFailedToParseJsonRpc,
                          getResponseCode(response_headers));
      break;
    }
    json ret = {
        {McpConstants::JSONRPC_FIELD, McpConstants::JSONRPC_VERSION},
        {McpConstants::ID_FIELD, *session_id_},
        {McpConstants::RESULT_FIELD, tools},
    };

    response_body_str_ = ret.dump();
    setResponseMetadata(BridgeStatus::Ok, getResponseCode(response_headers));
    break;
  }
  case McpOperation::ToolsCall: {
    // The tool call response is in JSON REST format. Translates it to JSON-RPC.
    if (!utf8_range::IsStructurallyValid(absl::string_view(json_ptr, total_size))) {
      ENVOY_STREAM_LOG(
          warn,
          "API backend returns an invalid UTF-8 payload response. Returns error back to client.",
          *encoder_callbacks_);
      json response =
          translateJsonRestResponseToJsonRpc("Backend response returns an invalid UTF-8 payload.",
                                             *session_id_, true, is_stateless_request_);

      response_body_str_ = response.dump();
      setResponseMetadata(BridgeStatus::ResponseToolsCallInvalidUtf8,
                          getResponseCode(response_headers));
    } else {
      bool is_error = getResponseCode(response_headers) >= static_cast<int>(Http::Code::BadRequest);
      json response = translateJsonRestResponseToJsonRpc(
          absl::string_view(json_ptr, total_size), *session_id_, is_error, is_stateless_request_);

      response_body_str_ = response.dump();
      if (is_error) {
        setResponseMetadata(BridgeStatus::ResponseHttpStatusError,
                            getResponseCode(response_headers));
      } else {
        setResponseMetadata(BridgeStatus::Ok, getResponseCode(response_headers));
      }
    }
    break;
  }
  case McpOperation::OperationFailed: {
    // TODO(guoyilin42): Construct the full JSON-RPC error response directly in `sendErrorResponse`
    // to avoid this inefficient serialization-then-deserialization cycle and simplify the code.
    json error = json::parse(json_ptr, json_ptr + total_size, /*parser_callback_t=*/nullptr,
                             /*allow_exceptions=*/false);
    if (error.is_discarded()) {
      ENVOY_STREAM_LOG(error, "Failed to parse error response.", *encoder_callbacks_);
      return;
    }
    json ret = {{McpConstants::JSONRPC_FIELD, McpConstants::JSONRPC_VERSION},
                // If the ID is missing in the request, the ID in the response should be null.
                {McpConstants::ID_FIELD, session_id_.has_value() ? *session_id_ : json(nullptr)},
                {McpConstants::ERROR_FIELD, error}};
    response_body_str_ = ret.dump();
    break;
  }
  default:
    break;
  }

  if (response_headers.has_value()) {
    if (mcp_operation_ == McpOperation::ToolsCall || mcp_operation_ == McpOperation::ToolsList) {
      const int status_code = getResponseCode(response_headers);
      // Overwrite response code to 200 OK unless it is 401 or 403. Non-200 responses
      // cause MCP clients to fail at the transport layer. 401 and 403 are preserved
      // as required by the MCP auth spec to drive OAuth handshake and step-up scope flows:
      // https://modelcontextprotocol.io/specification/2025-11-25/basic/authorization#error-handling
      // Note on 400 Bad Request: While the MCP authorization spec also includes HTTP 400 for
      // certain authorization errors, we assume authorization checks (e.g., OAuth token
      // validation) occur in filters before MCP transcoding, so any 400 error from the REST
      // backend is assumed to be an API error and is transformed into a standard JSON-RPC error.
      if (status_code != static_cast<int>(Http::Code::Unauthorized) &&
          status_code != static_cast<int>(Http::Code::Forbidden)) {
        response_headers->setStatus(enumToInt(Http::Code::OK));
      }
    }
    const auto transfer_encoding = response_headers->TransferEncoding();
    const bool is_chunked =
        transfer_encoding != nullptr &&
        absl::EqualsIgnoreCase(transfer_encoding->value().getStringView(),
                               Http::Headers::get().TransferEncodingValues.Chunked);
    if (is_chunked) {
      response_headers->removeContentLength();
    } else {
      response_headers->setContentLength(response_body_str_.size());
    }
    response_headers->setContentType(Http::Headers::get().ContentTypeValues.Json);
  }
}

void McpJsonRestBridgeFilter::mapMcpToolToApiBackend(
    const nlohmann::json& json_rpc, const McpJsonRestBridgePerRouteConfig* per_route_config) {
  const auto params_it = json_rpc.find(McpConstants::PARAMS_FIELD);
  if (params_it == json_rpc.end() || !params_it->is_object()) {
    ENVOY_STREAM_LOG(error,
                     "The tool call request is missing 'params' field or it's not an object.",
                     *decoder_callbacks_);
    sendErrorResponse(Http::Code::OK, BridgeStatus::RequestToolsCallToolNameMissing,
                      generateErrorJsonResponse(-32602, "Invalid params").dump(), nullptr,
                      McpConstants::Methods::TOOLS_CALL, json::object());
    return;
  }
  const auto& params = *params_it;

  const auto name_it = params.find(McpConstants::NAME_FIELD);
  if (name_it == params.end() || !name_it->is_string()) {
    ENVOY_STREAM_LOG(error, "Failed to get the name of the tool call request.",
                     *decoder_callbacks_);
    sendErrorResponse(Http::Code::OK, BridgeStatus::RequestToolsCallToolNameMissing,
                      generateErrorJsonResponse(-32602, "Tool name not found").dump(), nullptr,
                      McpConstants::Methods::TOOLS_CALL, params);
    return;
  }
  const auto& tool_name = name_it->get<std::string>();

  absl::StatusOr<envoy::extensions::filters::http::mcp_json_rest_bridge::v3::HttpRule> http_rule =
      (per_route_config == nullptr) ? config_->getHttpRule(tool_name, server_name_, path_)
                                    : per_route_config->getHttpRule(tool_name, server_name_, path_);

  if (!http_rule.ok()) {
    ENVOY_STREAM_LOG(error, "Failed to get http rule for method: {}", *decoder_callbacks_,
                     tool_name);
    sendErrorResponse(Http::Code::OK, BridgeStatus::RequestToolsCallToolNameUnknown,
                      generateErrorJsonResponse(-32602, "Unknown tool").dump(), nullptr,
                      McpConstants::Methods::TOOLS_CALL, params);
    return;
  }

  // Set the per-request streaming flag based on the tool's config.
  text_content_streaming_enabled_ =
      (per_route_config == nullptr)
          ? config_->textContentStreamingEnabled(tool_name, server_name_, path_)
          : per_route_config->textContentStreamingEnabled(tool_name, server_name_, path_);

  const auto arguments_it = params.find(McpConstants::ARGUMENTS_FIELD);
  if (arguments_it != params.end() && !arguments_it->is_object()) {
    ENVOY_STREAM_LOG(error, "The arguments of the tool call request must be an object.",
                     *decoder_callbacks_);
    sendErrorResponse(Http::Code::OK, BridgeStatus::RequestToolsCallArgumentsMalformed,
                      generateErrorJsonResponse(-32602, "Tool arguments must be an object").dump(),
                      nullptr, McpConstants::Methods::TOOLS_CALL, params);
    return;
  }

  const nlohmann::json empty_arguments = nlohmann::json::object();
  const nlohmann::json& arguments = arguments_it != params.end() ? *arguments_it : empty_arguments;

  if (is_stateless_request_) {
    const std::vector<McpParamHeaderMapping>& mcp_param_headers =
        (per_route_config == nullptr)
            ? config_->mcpParamHeaders(tool_name, server_name_, path_)
            : per_route_config->mcpParamHeaders(tool_name, server_name_, path_);
    if (!validateMcpParamHeaders(mcp_param_headers, arguments, params,
                                 decoder_callbacks_->requestHeaders())) {
      return;
    }
  }

  BridgeStatus bridge_status = BridgeStatus::Ok;
  absl::StatusOr<HttpRequest> http_request = buildHttpRequest(*http_rule, arguments, bridge_status);
  if (!http_request.ok()) {
    ENVOY_STREAM_LOG(error, "Failed to build HTTP request for method: {} with status: {}",
                     *decoder_callbacks_, tool_name, http_request.status());
    sendErrorResponse(Http::Code::OK, bridge_status,
                      generateErrorJsonResponse(-32602, http_request.status().message()).dump(),
                      nullptr, McpConstants::Methods::TOOLS_CALL, params);
    return;
  }

  request_body_str_ = http_request->body.is_null() ? "" : http_request->body.dump();
  ENVOY_STREAM_LOG(debug, "Mapping MCP tool to HTTP request url: {} method: {} body: {}",
                   *decoder_callbacks_, http_request->url, http_request->method, request_body_str_);

  auto request_headers = decoder_callbacks_->requestHeaders();
  if (request_headers.has_value()) {
    request_headers->setPath(http_request->url);
    request_headers->setMethod(http_request->method);
    const auto transfer_encoding = request_headers->TransferEncoding();
    const bool is_chunked =
        transfer_encoding != nullptr &&
        absl::EqualsIgnoreCase(transfer_encoding->value().getStringView(),
                               Http::Headers::get().TransferEncodingValues.Chunked);
    if (is_chunked) {
      request_headers->removeContentLength();
    } else {
      request_headers->setContentLength(request_body_str_.size());
    }
    request_headers->setContentType(Http::Headers::get().ContentTypeValues.Json);
    // Set AcceptEncoding to "identity" to prevent server encoding the response.
    request_headers->setCopy(Http::CustomHeaders::get().AcceptEncoding,
                             Http::CustomHeaders::get().AcceptEncodingValues.Identity);

    // Add header parameters.
    for (const auto& [key, value] : http_request->headers_params) {
      Http::LowerCaseString lower_key(key);
      absl::string_view key_view = lower_key.get();
      if (key_view == "content-length" || key_view == "transfer-encoding" || key_view == "host" ||
          key_view == ":authority" || key_view == "cookie" || key_view == "accept-encoding" ||
          absl::StartsWith(key_view, ThreadSafeSingleton<Http::PrefixValue>::get().prefix())) {
        ENVOY_STREAM_LOG(warn, "Ignoring restricted header parameter: {}", *decoder_callbacks_,
                         key);
        continue;
      }
      ENVOY_STREAM_LOG(debug, "Adding header: {} with value: {}", *decoder_callbacks_, key, value);
      request_headers->setCopy(lower_key, value);
    }

    // Add cookie parameters.
    if (!http_request->cookies_params.empty()) {
      ENVOY_STREAM_LOG(debug, "Adding cookie: {}", *decoder_callbacks_,
                       absl::StrJoin(http_request->cookies_params, "; ", absl::PairFormatter("=")));
      request_headers->addCopy(
          Envoy::Http::Headers::get().Cookie,
          absl::StrJoin(http_request->cookies_params, "; ", absl::PairFormatter("=")));
    }
  }

  if (config_->clearRouteCache() && decoder_callbacks_->downstreamCallbacks().has_value()) {
    decoder_callbacks_->downstreamCallbacks()->clearRouteCache();
  }
  setParsingMetadata(McpConstants::Methods::TOOLS_CALL, params);
}

void McpJsonRestBridgeFilter::sendErrorResponse(
    Http::Code response_code, BridgeStatus status, absl::string_view response_body,
    std::function<void(Http::ResponseHeaderMap&)> modify_headers, absl::string_view method,
    const nlohmann::json& params, Grpc::Status::GrpcStatus grpc_status) {
  ENVOY_STREAM_LOG(error, "Sending error response with status: {}", *decoder_callbacks_,
                   bridgeStatusToString(status));
  status_ = status;
  if (!isHttpTransportError(status)) {
    mcp_operation_ = McpOperation::OperationFailed;
  }
  setParsingMetadata(method, params);

  // The Streamable HTTP transport requires an HTTP error status for a rejected notification:
  // https://modelcontextprotocol.io/specification/2026-07-28/basic/transports/streamable-http
  const Http::Code code = (is_notification_ && response_code == Http::Code::OK)
                              ? Http::Code::BadRequest
                              : response_code;
  decoder_callbacks_->sendLocalReply(code, response_body, modify_headers, grpc_status,
                                     bridgeStatusToString(status));
}

void McpJsonRestBridgeFilter::setDynamicMetadata() {
  Protobuf::Struct dynamic_metadata;
  (*dynamic_metadata.mutable_fields())[BridgeStatusValues::STATUS].set_string_value(
      std::string(bridgeStatusToString(status_)));

  if (!mcp_method_.empty()) {
    (*dynamic_metadata.mutable_fields())[McpConstants::METHOD_FIELD].set_string_value(mcp_method_);
  }
  if (has_params_) {
    *(*dynamic_metadata.mutable_fields())[McpConstants::PARAMS_FIELD].mutable_struct_value() =
        mcp_params_;
  }
  if (backend_response_code_.has_value()) {
    (*dynamic_metadata.mutable_fields())[McpConstants::BACKEND_RESPONSE_CODE_FIELD]
        .set_number_value(*backend_response_code_);
  }

  decoder_callbacks_->streamInfo().setDynamicMetadata(
      std::string(decoder_callbacks_->filterConfigName()), dynamic_metadata);
  ENVOY_STREAM_LOG(debug, "MCP JSON REST Bridge filter set dynamic metadata: {}",
                   *decoder_callbacks_, dynamic_metadata.DebugString());
}

void McpJsonRestBridgeFilter::setParsingMetadata(absl::string_view method,
                                                 const nlohmann::json& params) {
  if (!config_->shouldStoreToDynamicMetadata()) {
    return;
  }

  mcp_method_ = std::string(method);
  has_params_ = false;
  mcp_params_.Clear();
  if (params.is_object() && !params.empty()) {
    absl::Status status = MessageUtil::loadFromJsonNoThrow(params.dump(), mcp_params_);
    if (status.ok()) {
      has_params_ = !mcp_params_.fields().empty();
    } else {
      ENVOY_STREAM_LOG(warn, "Failed to parse params as Protobuf Struct: {}", *decoder_callbacks_,
                       status);
    }
  }

  setDynamicMetadata();
}

void McpJsonRestBridgeFilter::setResponseMetadata(BridgeStatus status,
                                                  std::optional<uint64_t> response_code) {
  status_ = status;
  backend_response_code_ = response_code;
  if (!config_->shouldStoreToDynamicMetadata()) {
    return;
  }

  setDynamicMetadata();
}

Http::FilterDataStatus McpJsonRestBridgeFilter::encodeStreamingData(Buffer::Instance& data,
                                                                    bool end_stream) {
  uint64_t len = data.length();
  // Note: An empty chunk can arrive when the upstream uses the body + trailer pattern (end_stream
  // is false on the last data frame). It is a no-op here; the suffix will be appended in
  // encodeTrailers.
  absl::string_view chunk(static_cast<const char*>(data.linearize(len)), len);

  absl::StatusOr<std::string> payload = prepareStreamingPayload(chunk, end_stream);
  if (!payload.ok()) {
    ENVOY_STREAM_LOG(error, "Streaming payload preparation error: {}", *encoder_callbacks_,
                     payload.status());
    // prepareStreamingPayload only fails when SSE event buffering exceeds max_response_body_size.
    // Reuse backend_response_code_ because encodeHeaders already overwrote response_headers status.
    setResponseMetadata(BridgeStatus::ResponseTooLarge, backend_response_code_);
    json error_json = {
        {McpConstants::JSONRPC_FIELD, McpConstants::JSONRPC_VERSION},
        {McpConstants::ID_FIELD, session_id_.has_value() ? *session_id_ : json(nullptr)},
        {McpConstants::ERROR_FIELD, generateErrorJsonResponse(-32000, payload.status().message())}};
    encoder_callbacks_->sendLocalReply(
        Http::Code::InternalServerError, error_json.dump(),
        [](Http::ResponseHeaderMap& headers) {
          headers.setContentType(Http::Headers::get().ContentTypeValues.Json);
        },
        Grpc::Status::WellKnownGrpcStatus::Internal,
        "mcp_json_rest_bridge_filter_streaming_payload_preparation_error");
    return Http::FilterDataStatus::StopIterationNoBuffer;
  }
  std::string output_to_add = *std::move(payload);

  data.drain(len);
  // Note: UTF-8 structural validation (i.e., utf8_range::IsStructurallyValid) is omitted
  // in the streaming fast-path due to the stateless nature of chunk processing (which lacks
  // a stateful UTF-8 validator to track multi-byte character boundaries across chunk limits).
  // If the upstream backend returns invalid UTF-8, it will be streamed to the client as-is,
  // which may cause the client to fail parsing the final JSON.
  if (is_first_streaming_chunk_) {
    ENVOY_STREAM_LOG(debug,
                     "Streaming: emitting prefix + first chunk ({} raw bytes, {} escaped bytes).",
                     *encoder_callbacks_, len, output_to_add.size());
    data.add(streaming_json_prefix_);
    is_first_streaming_chunk_ = false;
  } else {
    ENVOY_STREAM_LOG(debug, "Streaming: forwarding chunk ({} raw bytes, {} escaped bytes).",
                     *encoder_callbacks_, len, output_to_add.size());
  }
  data.add(output_to_add);
  if (end_stream) {
    ENVOY_STREAM_LOG(debug, "Streaming: appending suffix, stream complete.", *encoder_callbacks_);
    data.add(streaming_json_suffix_);
  }
  return Http::FilterDataStatus::Continue;
}

absl::StatusOr<std::string> McpJsonRestBridgeFilter::processSseResponse(absl::string_view chunk,
                                                                        bool end_stream) {
  absl::StatusOr<std::vector<std::string>> event_payloads =
      sse_response_extractor_.processChunk(chunk, end_stream);
  if (!event_payloads.ok()) {
    return event_payloads.status();
  }
  std::string output;
  for (const auto& event_payload : *event_payloads) {
    std::string escaped_payload =
        JsonEscaper::escapeString(event_payload, JsonEscaper::extraSpace(event_payload));
    std::string serialized_item =
        absl::StrCat("{\"", McpConstants::TYPE_FIELD, "\":\"", McpConstants::TEXT_FIELD, "\",\"",
                     McpConstants::TEXT_FIELD, "\":\"", escaped_payload, "\"}");
    if (!is_first_sse_event_) {
      absl::StrAppend(&output, ",");
    } else {
      is_first_sse_event_ = false;
    }
    absl::StrAppend(&output, serialized_item);
  }
  return output;
}

absl::StatusOr<std::string>
McpJsonRestBridgeFilter::prepareStreamingPayload(absl::string_view chunk, bool end_stream) {
  if (is_sse_response_) {
    return processSseResponse(chunk, end_stream);
  }
  return JsonEscaper::escapeString(chunk, JsonEscaper::extraSpace(chunk));
}

absl::Status McpJsonRestBridgeFilter::validateJsonRpcIdAndMethod(const nlohmann::json& json_rpc) {
  if (!json_rpc.is_object()) {
    sendErrorResponse(Http::Code::OK, BridgeStatus::RequestMcpMethodMalformed,
                      generateErrorJsonResponse(-32600, "Missing MCP method field").dump());
    return absl::InvalidArgumentError("Missing MCP method field");
  }
  absl::StatusOr<nlohmann::json> session_id = getSessionId(json_rpc);
  if (session_id.ok()) {
    session_id_ = *session_id;
  }
  if (!json_rpc.contains(McpConstants::METHOD_FIELD)) {
    sendErrorResponse(Http::Code::OK, BridgeStatus::RequestMcpMethodMalformed,
                      generateErrorJsonResponse(-32600, "Missing MCP method field").dump());
    return absl::InvalidArgumentError("Missing MCP method field");
  } else if (!json_rpc[McpConstants::METHOD_FIELD].is_string()) {
    sendErrorResponse(Http::Code::OK, BridgeStatus::RequestMcpMethodMalformed,
                      generateErrorJsonResponse(-32600, "MCP method field is not a string").dump());
    return absl::InvalidArgumentError("MCP method field is not a string");
  } else if (!json_rpc.contains(McpConstants::ID_FIELD) &&
             absl::StartsWith(json_rpc[McpConstants::METHOD_FIELD].get<absl::string_view>(),
                              McpConstants::Methods::NOTIFICATION_PREFIX)) {
    // A notification, i.e. a message without an "id" member whose method is an MCP notification,
    // is not required to have an ID field.
    is_notification_ = true;
  } else if (!session_id.ok()) {
    sendErrorResponse(Http::Code::OK, BridgeStatus::RequestIdNotFound,
                      generateErrorJsonResponse(-32600, "Missing ID field").dump(), nullptr,
                      json_rpc[McpConstants::METHOD_FIELD].get<std::string>(),
                      json_rpc.contains(McpConstants::PARAMS_FIELD)
                          ? json_rpc[McpConstants::PARAMS_FIELD]
                          : json::object());
    return absl::InvalidArgumentError("Missing ID field");
  }

  const auto jsonrpc_it = json_rpc.find(McpConstants::JSONRPC_FIELD);
  if (jsonrpc_it == json_rpc.end() || !jsonrpc_it->is_string() ||
      jsonrpc_it->get_ref<const std::string&>() != McpConstants::JSONRPC_VERSION) {
    sendErrorResponse(
        Http::Code::OK, BridgeStatus::RequestJsonRpcVersionInvalid,
        generateErrorJsonResponse(-32600, "Invalid or missing jsonrpc version").dump(), nullptr,
        json_rpc[McpConstants::METHOD_FIELD].get_ref<const std::string&>(),
        json_rpc.contains(McpConstants::PARAMS_FIELD) ? json_rpc[McpConstants::PARAMS_FIELD]
                                                      : json::object());
    return absl::InvalidArgumentError("Invalid or missing jsonrpc version");
  }
  return absl::OkStatus();
}

} // namespace McpJsonRestBridge
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
