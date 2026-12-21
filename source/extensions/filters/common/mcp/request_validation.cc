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
  const auto& json_ct = Http::Headers::get().ContentTypeValues.Json;
  return absl::StartsWithIgnoreCase(content_type, json_ct) &&
         (content_type.size() == json_ct.size() || content_type[json_ct.size()] == ';' ||
          content_type[json_ct.size()] == ' ' || content_type[json_ct.size()] == '\t' ||
          content_type[json_ct.size()] == ',');
}

bool isValidMcpPostAccept(const Http::RequestHeaderMap& headers) {
  const auto& accepts = headers.get(Http::CustomHeaders::get().Accept);
  if (accepts.empty()) {
    return false;
  }

  // Check for Accept header containing text/event-stream and application/json.
  bool has_sse = false;
  bool has_json = false;

  for (size_t i = 0; i < accepts.size(); ++i) {
    const absl::string_view value = accepts[i]->value().getStringView();
    if (absl::StrContains(value, "*/*")) {
      has_sse = true;
      has_json = true;
    }
    if (!has_sse &&
        absl::StrContains(value, Http::Headers::get().ContentTypeValues.TextEventStream)) {
      has_sse = true;
    }
    if (!has_json && absl::StrContains(value, Http::Headers::get().ContentTypeValues.Json)) {
      has_json = true;
    }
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
