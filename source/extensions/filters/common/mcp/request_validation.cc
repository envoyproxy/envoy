#include "source/extensions/filters/common/mcp/request_validation.h"

#include "source/common/http/headers.h"

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace Mcp {
namespace {

// Splits input on unquoted occurrences of delimiter, respecting RFC 9110 quoted-strings and
// backslash escapes so delimiters inside quoted parameter values are not treated as separators.
template <typename Fn> void forEachUnquotedToken(absl::string_view input, char delimiter, Fn&& fn) {
  bool in_quotes = false;
  bool escaped = false;
  size_t start = 0;

  for (size_t i = 0; i < input.size(); ++i) {
    const char c = input[i];
    if (in_quotes) {
      if (escaped) {
        escaped = false;
      } else if (c == '\\') {
        escaped = true;
      } else if (c == '"') {
        in_quotes = false;
      }
    } else if (c == '"') {
      in_quotes = true;
    } else if (c == delimiter) {
      fn(input.substr(start, i - start));
      start = i + 1;
    }
  }
  fn(input.substr(start));
}

// Returns true if a semicolon-delimited media-range parameter list has no q parameter or a valid
// RFC 9110 Section 12.4.2 qvalue strictly greater than 0 and at most 1.
bool isMediaRangeAcceptable(absl::string_view params) {
  bool acceptable = true;
  forEachUnquotedToken(params, ';', [&](absl::string_view param) {
    param = absl::StripAsciiWhitespace(param);
    const size_t eq = param.find('=');
    if (eq == absl::string_view::npos) {
      return;
    }
    const absl::string_view key = absl::StripAsciiWhitespace(param.substr(0, eq));
    if (!absl::EqualsIgnoreCase(key, "q")) {
      return;
    }
    const absl::string_view value = absl::StripAsciiWhitespace(param.substr(eq + 1));
    double q = 0.0;
    if (!absl::SimpleAtod(value, &q) || !(q > 0.0 && q <= 1.0)) {
      acceptable = false;
    }
  });
  return acceptable;
}

// Tracks the highest-specificity Accept match for a target media type
// (*/* = 1 < type/* = 2 < type/subtype = 3), failing closed on equal-specificity ties.
struct MediaRangeMatch {
  int specificity{0};
  bool allowed{false};

  void update(int spec, bool is_allowed) {
    if (spec > specificity || (spec == specificity && !is_allowed)) {
      specificity = spec;
      allowed = is_allowed;
    }
  }
};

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

  const auto& content_types = Http::Headers::get().ContentTypeValues;
  MediaRangeMatch json_match;
  MediaRangeMatch sse_match;

  for (size_t i = 0; i < accepts.size(); ++i) {
    const absl::string_view header_value = accepts[i]->value().getStringView();
    forEachUnquotedToken(header_value, ',', [&](absl::string_view entry) {
      entry = absl::StripAsciiWhitespace(entry);
      if (entry.empty()) {
        return;
      }

      const size_t semicolon = entry.find(';');
      const absl::string_view media_type = absl::StripAsciiWhitespace(
          semicolon == absl::string_view::npos ? entry : entry.substr(0, semicolon));
      const bool acceptable = semicolon == absl::string_view::npos ||
                              isMediaRangeAcceptable(entry.substr(semicolon + 1));

      if (media_type == "*/*") {
        json_match.update(1, acceptable);
        sse_match.update(1, acceptable);
      } else if (absl::EqualsIgnoreCase(media_type, "application/*")) {
        json_match.update(2, acceptable);
      } else if (absl::EqualsIgnoreCase(media_type, "text/*")) {
        sse_match.update(2, acceptable);
      } else if (absl::EqualsIgnoreCase(media_type, content_types.Json)) {
        json_match.update(3, acceptable);
      } else if (absl::EqualsIgnoreCase(media_type, content_types.TextEventStream)) {
        sse_match.update(3, acceptable);
      }
    });
  }

  return json_match.allowed && sse_match.allowed;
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
