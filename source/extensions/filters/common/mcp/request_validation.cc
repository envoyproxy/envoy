#include "source/extensions/filters/common/mcp/request_validation.h"

#include "source/common/http/headers.h"

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace Mcp {
namespace {

// Returns true if a semicolon-delimited media-range parameter list contains a quality value of
// zero (e.g., "q=0", "q=0.0", "q=0.000"), indicating the media range is not acceptable per
// RFC 9110 Section 12.4.2.
bool hasZeroQualityParameter(absl::string_view params) {
  for (absl::string_view param : absl::StrSplit(params, ';', absl::SkipEmpty())) {
    param = absl::StripAsciiWhitespace(param);
    const size_t eq = param.find('=');
    if (eq == absl::string_view::npos) {
      continue;
    }
    const absl::string_view key = absl::StripAsciiWhitespace(param.substr(0, eq));
    if (!absl::EqualsIgnoreCase(key, "q")) {
      continue;
    }
    const absl::string_view value = absl::StripAsciiWhitespace(param.substr(eq + 1));
    double q = 0.0;
    if (absl::SimpleAtod(value, &q) && q == 0.0) {
      return true;
    }
  }
  return false;
}

} // namespace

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

  // Parse Accept media ranges per RFC 9110 Section 12.5.1 (case-insensitive exact media type or
  // wildcard matching, ignoring media-range parameters except q=0 exclusions).
  const auto& content_types = Http::Headers::get().ContentTypeValues;
  bool has_sse = false;
  bool has_json = false;
  bool sse_excluded = false;
  bool json_excluded = false;

  for (size_t i = 0; i < accepts.size(); ++i) {
    const absl::string_view header_value = accepts[i]->value().getStringView();
    for (absl::string_view entry : absl::StrSplit(header_value, ',', absl::SkipEmpty())) {
      entry = absl::StripAsciiWhitespace(entry);
      if (entry.empty()) {
        continue;
      }

      const size_t semicolon = entry.find(';');
      const absl::string_view media_type = absl::StripAsciiWhitespace(
          semicolon == absl::string_view::npos ? entry : entry.substr(0, semicolon));
      const absl::string_view params =
          semicolon == absl::string_view::npos ? absl::string_view() : entry.substr(semicolon + 1);

      if (!params.empty() && hasZeroQualityParameter(params)) {
        if (absl::EqualsIgnoreCase(media_type, content_types.Json)) {
          json_excluded = true;
        } else if (absl::EqualsIgnoreCase(media_type, content_types.TextEventStream)) {
          sse_excluded = true;
        }
        continue;
      }

      if (media_type == "*/*") {
        has_json = true;
        has_sse = true;
      } else if (absl::EqualsIgnoreCase(media_type, content_types.Json) ||
                 absl::EqualsIgnoreCase(media_type, "application/*")) {
        has_json = true;
      } else if (absl::EqualsIgnoreCase(media_type, content_types.TextEventStream) ||
                 absl::EqualsIgnoreCase(media_type, "text/*")) {
        has_sse = true;
      }
    }
  }

  return has_json && has_sse && !json_excluded && !sse_excluded;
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
