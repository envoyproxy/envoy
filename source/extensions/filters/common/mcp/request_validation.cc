#include "source/extensions/filters/common/mcp/request_validation.h"

#include "source/common/http/headers.h"

#include "absl/strings/match.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace Mcp {

bool isValidMcpPostContentType(const Http::RequestHeaderMap& headers) {
  // Content-Type is JSON if it is exactly "application/json" or starts with
  // "application/json" (case-insensitively) followed by ';', ' ', '\t', or ','
  // (for parameters like charset or coalesced Content-Type headers).
  // This rejects related but distinct types like application/json-patch+json.
  const absl::string_view content_type = headers.getContentTypeValue();
  const absl::string_view json_ct = Http::Headers::get().ContentTypeValues.Json;
  if (!absl::StartsWithIgnoreCase(content_type, json_ct)) {
    return false;
  }
  if (content_type.size() == json_ct.size()) {
    return true;
  }
  const char delimiter = content_type[json_ct.size()];
  return delimiter == ';' || delimiter == ' ' || delimiter == '\t' || delimiter == ',';
}

bool isValidMcpPostAccept(const Http::RequestHeaderMap& headers) {
  const auto& accepts = headers.get(Http::CustomHeaders::get().Accept);
  if (accepts.empty()) {
    return false;
  }

  // Check for Accept header containing both text/event-stream and application/json (or */*).
  const auto& content_types = Http::Headers::get().ContentTypeValues;
  bool has_sse = false;
  bool has_json = false;

  for (size_t i = 0; i < accepts.size(); ++i) {
    const absl::string_view value = accepts[i]->value().getStringView();
    if (absl::StrContains(value, "*/*")) {
      return true;
    }
    has_sse = has_sse || absl::StrContains(value, content_types.TextEventStream);
    has_json = has_json || absl::StrContains(value, content_types.Json);
    if (has_sse && has_json) {
      return true;
    }
  }

  return false;
}

bool isValidMcpPostRequest(const Http::RequestHeaderMap& headers) {
  return headers.getMethodValue() == Http::Headers::get().MethodValues.Post &&
         isValidMcpPostContentType(headers) && isValidMcpPostAccept(headers);
}

} // namespace Mcp
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
