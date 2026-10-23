#include "source/extensions/filters/http/jwt_authn/extractor.h"

#include <algorithm>
#include <memory>

#include "envoy/extensions/filters/http/jwt_authn/v3/config.pb.h"

#include "source/common/common/utility.h"
#include "source/common/http/header_utility.h"
#include "source/common/http/headers.h"
#include "source/common/http/utility.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/singleton/const_singleton.h"

#include "absl/container/btree_map.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"

using envoy::extensions::filters::http::jwt_authn::v3::JwtProvider;
using Envoy::Http::LowerCaseString;

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace JwtAuthn {
namespace {

/**
 * Check Issuer specified in Provider
 */
class JwtIssuerChecker {
public:
  // add a specified issuer from JwtProvider.
  void add(const std::string& issuer) {
    // If a specified issuer is empty, it means to allow all issuers.
    if (issuer.empty()) {
      allow_all_ = true;
    } else {
      specified_issuers_.insert(issuer);
    }
  }

  // check if a jwt issuer is allowed
  bool check(const std::string& jwt_issuer) const {
    if (allow_all_) {
      return true;
    }
    return specified_issuers_.contains(jwt_issuer);
  }

private:
  // If true, all issuers are ok
  bool allow_all_{false};
  // Only these specified issuers are allowed.
  absl::flat_hash_set<std::string> specified_issuers_;
};

/**
 * Constant values
 */
struct JwtConstValueStruct {
  // The header value prefix for Authorization.
  const std::string BearerPrefix{"Bearer "};

  // The default query parameter name to extract JWT
  const std::string AccessTokenParam{"access_token"};
};
using JwtConstValues = ConstSingleton<JwtConstValueStruct>;

// A base JwtLocation object to store token and specified_issuers.
class JwtLocationBase : public JwtLocation {
public:
  JwtLocationBase(const std::string& token, const JwtIssuerChecker& issuer_checker)
      : token_(token), issuer_checker_(issuer_checker) {}

  // Get the token string
  const std::string& token() const override { return token_; }

  // Check if an issuer has specified the location.
  bool isIssuerAllowed(const std::string& jwt_issuer) const override {
    return issuer_checker_.check(jwt_issuer);
  }

private:
  // Extracted token.
  const std::string token_;
  // Issuer checker
  const JwtIssuerChecker& issuer_checker_;
};

// The JwtLocation for header extraction.
class JwtHeaderLocation : public JwtLocationBase {
public:
  JwtHeaderLocation(const std::string& token, const JwtIssuerChecker& issuer_checker,
                    const LowerCaseString& header)
      : JwtLocationBase(token, issuer_checker), header_(header) {}

  void removeJwt(Http::RequestHeaderMap& headers) const override { headers.remove(header_); }

private:
  // the header name the JWT is extracted from.
  const LowerCaseString& header_;
};

// The JwtLocation for param extraction.
class JwtParamLocation : public JwtLocationBase {
public:
  JwtParamLocation(const std::string& token, const JwtIssuerChecker& issuer_checker,
                   const std::string& param)
      : JwtLocationBase(token, issuer_checker), param_(param) {}

  void removeJwt(Http::RequestHeaderMap& headers) const override {
    const Http::HeaderEntry* path_entry = headers.Path();
    if (path_entry == nullptr) {
      return;
    }
    if (!Runtime::runtimeFeatureEnabled(
            "envoy.reloadable_features.jwt_authn_remove_query_param_in_place")) {
      Http::Utility::QueryParamsMulti query_params =
          Http::Utility::QueryParamsMulti::parseAndDecodeQueryString(
              path_entry->value().getStringView());
      query_params.remove(param_);
      headers.setPath(query_params.replaceQueryString(path_entry->value()));
      return;
    }

    const absl::string_view path = path_entry->value().getStringView();
    const size_t query_start = path.find('?');
    if (query_start == absl::string_view::npos) {
      return;
    }

    // Drop only the token parameter and keep the rest of the query string as sent: same order,
    // same encoding, and no "=" added to valueless parameters.
    std::string updated_path(path.substr(0, query_start + 1));
    bool first = true;
    for (absl::string_view param : absl::StrSplit(path.substr(query_start + 1), '&')) {
      const absl::string_view name = param.substr(0, param.find('='));
      if (Http::Utility::PercentEncoding::decode(name) == param_) {
        continue;
      }
      if (!first) {
        updated_path.push_back('&');
      }
      absl::StrAppend(&updated_path, param);
      first = false;
    }
    if (updated_path.size() == query_start + 1) {
      // Nothing is left of the query, so drop the "?".
      updated_path.pop_back();
    }
    headers.setPath(updated_path);
  }

private:
  // the param name the JWT is extracted from.
  const std::string& param_;
};

// The JwtLocation for cookie extraction.
class JwtCookieLocation : public JwtLocationBase {
public:
  JwtCookieLocation(const std::string& token, const JwtIssuerChecker& issuer_checker)
      : JwtLocationBase(token, issuer_checker) {}

  void removeJwt(Http::RequestHeaderMap&) const override {
    // TODO(theshubhamp): remove JWT from cookies.
  }
};

/**
 * The class implements Extractor interface
 *
 */
class ExtractorImpl : public Logger::Loggable<Logger::Id::jwt>, public Extractor {
public:
  ExtractorImpl(const JwtProvider& provider);

  ExtractorImpl(
      const std::vector<const envoy::extensions::filters::http::jwt_authn::v3::JwtProvider*>&
          providers);

  std::vector<JwtLocationConstPtr> extract(const Http::RequestHeaderMap& headers) const override;

  void sanitizeHeaders(Http::RequestHeaderMap& headers) const override;

private:
  // add a header config
  void addHeaderConfig(const std::string& issuer, const Http::LowerCaseString& header_name,
                       const std::string& value_prefix);
  // add a query param config
  void addQueryParamConfig(const std::string& issuer, const std::string& param);
  // add a query param config
  void addCookieConfig(const std::string& issuer, const std::string& cookie);
  // ctor helper for a jwt provider config
  void addProvider(const JwtProvider& provider);

  // @return what should be the 3-part base64url-encoded substring; see RFC-7519
  absl::string_view extractJWT(absl::string_view value_str,
                               absl::string_view::size_type after) const;

  // HeaderMap value type to store prefix and issuers that specified this
  // header.
  struct HeaderLocationSpec {
    HeaderLocationSpec(const Http::LowerCaseString& header, const std::string& value_prefix,
                       bool case_insensitive)
        : header_(header), value_prefix_(value_prefix), case_insensitive_(case_insensitive) {}
    // The header name.
    Http::LowerCaseString header_;
    // The value prefix. e.g. for "Bearer <token>", the value_prefix is "Bearer ".
    std::string value_prefix_;
    // The Bearer authentication scheme is case-insensitive in Authorization headers.
    const bool case_insensitive_;
    // Issuers that specified this header.
    JwtIssuerChecker issuer_checker_;
  };
  using HeaderLocationSpecPtr = std::unique_ptr<HeaderLocationSpec>;
  using HeaderLocationMap = std::map<std::string, HeaderLocationSpecPtr>;
  // The map of (header + value_prefix) to HeaderLocationSpecPtr
  HeaderLocationMap header_locations_;
  // Keep both configurations so runtime changes also restore the original issuer grouping.
  HeaderLocationMap case_insensitive_header_locations_;

  // ParamMap value type to store issuers that specified this header.
  struct ParamLocationSpec {
    // Issuers that specified this param.
    JwtIssuerChecker issuer_checker_;
  };
  // The map of a parameter key to set of issuers specified the parameter
  std::map<std::string, ParamLocationSpec> param_locations_;

  // CookieMap value type to store issuers that specified this cookie.
  struct CookieLocationSpec {
    // Issuers that specified this param.
    JwtIssuerChecker issuer_checker_;
  };
  // The map of a cookie key to set of issuers specified the cookie.
  absl::btree_map<std::string, CookieLocationSpec> cookie_locations_;

  std::vector<LowerCaseString> headers_to_sanitize_;
};

ExtractorImpl::ExtractorImpl(const JwtProvider& provider) { addProvider(provider); }

ExtractorImpl::ExtractorImpl(const JwtProviderList& providers) {
  for (const auto& provider : providers) {
    ASSERT(provider);
    addProvider(*provider);
  }
}

void ExtractorImpl::addProvider(const JwtProvider& provider) {
  for (const auto& header : provider.from_headers()) {
    addHeaderConfig(provider.issuer(), LowerCaseString(header.name()), header.value_prefix());
  }
  for (const std::string& param : provider.from_params()) {
    addQueryParamConfig(provider.issuer(), param);
  }
  for (const std::string& cookie : provider.from_cookies()) {
    addCookieConfig(provider.issuer(), cookie);
  }
  // If not specified, use default locations.
  if (provider.from_headers().empty() && provider.from_params().empty() &&
      provider.from_cookies().empty()) {
    addHeaderConfig(provider.issuer(), Http::CustomHeaders::get().Authorization,
                    JwtConstValues::get().BearerPrefix);
    addQueryParamConfig(provider.issuer(), JwtConstValues::get().AccessTokenParam);
  }
  if (!provider.forward_payload_header().empty()) {
    headers_to_sanitize_.emplace_back(provider.forward_payload_header());
  }

  for (const auto& header_and_claim : provider.claim_to_headers()) {
    headers_to_sanitize_.emplace_back(header_and_claim.header_name());
  }
}

void ExtractorImpl::addHeaderConfig(const std::string& issuer, const LowerCaseString& header_name,
                                    const std::string& value_prefix) {
  ENVOY_LOG(debug, "addHeaderConfig for issuer {} at {}", issuer, header_name.get());
  const bool case_insensitive =
      header_name == Http::CustomHeaders::get().Authorization &&
      absl::EqualsIgnoreCase(value_prefix, JwtConstValues::get().BearerPrefix);
  const auto add_location = [&](HeaderLocationMap& locations, const std::string& prefix,
                                bool ignore_case) {
    const std::string map_key = header_name.get() + prefix;
    auto& header_location_spec = locations[map_key];
    if (!header_location_spec) {
      header_location_spec = std::make_unique<HeaderLocationSpec>(header_name, prefix, ignore_case);
    }
    header_location_spec->issuer_checker_.add(issuer);
  };
  add_location(header_locations_, value_prefix, false);
  add_location(case_insensitive_header_locations_,
               case_insensitive ? JwtConstValues::get().BearerPrefix : value_prefix,
               case_insensitive);
}

void ExtractorImpl::addQueryParamConfig(const std::string& issuer, const std::string& param) {
  auto& param_location_spec = param_locations_[param];
  param_location_spec.issuer_checker_.add(issuer);
}

void ExtractorImpl::addCookieConfig(const std::string& issuer, const std::string& cookie) {
  auto& cookie_location_spec = cookie_locations_[cookie];
  cookie_location_spec.issuer_checker_.add(issuer);
}

std::vector<JwtLocationConstPtr>
ExtractorImpl::extract(const Http::RequestHeaderMap& headers) const {
  std::vector<JwtLocationConstPtr> tokens;

  // Check header locations first
  const auto& header_locations =
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.jwt_authn_case_insensitive_bearer")
          ? case_insensitive_header_locations_
          : header_locations_;
  for (const auto& location_it : header_locations) {
    const auto& location_spec = location_it.second;
    ENVOY_LOG(debug, "extract {}", location_it.first);
    auto header_value = headers.get(location_spec->header_);
    if (!header_value.empty()) {
      for (size_t i = 0; i < header_value.size(); i++) {
        auto value_str = header_value[i]->value().getStringView();
        if (!location_spec->value_prefix_.empty()) {
          const auto& prefix = location_spec->value_prefix_;
          auto pos = absl::string_view::npos;
          if (location_spec->case_insensitive_) {
            const auto prefix_it =
                std::search(value_str.begin(), value_str.end(), prefix.begin(), prefix.end(),
                            [](char lhs, char rhs) {
                              return absl::ascii_tolower(lhs) == absl::ascii_tolower(rhs);
                            });
            if (prefix_it != value_str.end()) {
              pos = prefix_it - value_str.begin();
            }
          } else {
            pos = value_str.find(prefix);
          }
          if (pos == absl::string_view::npos) {
            // value_prefix not found anywhere in value_str, so skip
            continue;
          }
          value_str = extractJWT(value_str, pos + location_spec->value_prefix_.length());
        }
        tokens.push_back(std::make_unique<const JwtHeaderLocation>(
            std::string(value_str), location_spec->issuer_checker_, location_spec->header_));
      }
    }
  }

  // Check query parameter locations only if query parameter locations specified and Path() is not
  // null
  if (!param_locations_.empty() && headers.Path() != nullptr) {
    const auto& params =
        Http::Utility::QueryParamsMulti::parseAndDecodeQueryString(headers.getPathValue());
    for (const auto& location_it : param_locations_) {
      const auto& param_key = location_it.first;
      const auto& location_spec = location_it.second;
      const auto& it = params.getFirstValue(param_key);
      if (it.has_value()) {
        tokens.push_back(std::make_unique<const JwtParamLocation>(
            it.value(), location_spec.issuer_checker_, param_key));
      }
    }
  }

  // Check cookie locations.
  if (!cookie_locations_.empty()) {
    const auto& cookies = Http::Utility::parseCookies(
        headers, [&](absl::string_view k) -> bool { return cookie_locations_.contains(k); });

    for (const auto& location_it : cookie_locations_) {
      const auto& cookie_key = location_it.first;
      const auto& location_spec = location_it.second;
      const auto& it = cookies.find(cookie_key);
      if (it != cookies.end()) {
        tokens.push_back(
            std::make_unique<const JwtCookieLocation>(it->second, location_spec.issuer_checker_));
      }
    }
  }

  return tokens;
}

// as specified in RFC-4648 § 5, plus dot (period, 0x2e), of which two are required in the JWT
constexpr absl::string_view ConstantBase64UrlEncodingCharsPlusDot =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.";

// Returns a token, not a URL: skips non-Base64Url-legal (or dot) characters, collects following
// Base64Url+dot string until first non-Base64Url char.
//
// The input parameters:
//    "value_str" - the header value string, perhaps "Bearer string....", and
//    "after" - the offset into that string after which to begin looking for JWT-legal characters
//
// For backwards compatibility, if it finds no suitable string, it returns value_str as-is.
//
// It is forgiving w.r.t. dots/periods, as the exact syntax will be verified after extraction.
//
// See RFC-7519 § 2, RFC-7515 § 2, and RFC-4648 "Base-N Encodings" § 5.
absl::string_view ExtractorImpl::extractJWT(absl::string_view value_str,
                                            absl::string_view::size_type after) const {
  const auto starting = value_str.find_first_of(ConstantBase64UrlEncodingCharsPlusDot, after);
  if (starting == value_str.npos) {
    return value_str;
  }

  // There should be two dots (periods; 0x2e) inside the string, but we don't verify that here
  return value_str.substr(starting);
}

void ExtractorImpl::sanitizeHeaders(Http::RequestHeaderMap& headers) const {
  for (const auto& header : headers_to_sanitize_) {
    headers.remove(header);
  }
}

} // namespace

ExtractorConstPtr Extractor::create(const JwtProvider& provider) {
  return std::make_unique<ExtractorImpl>(provider);
}

ExtractorConstPtr Extractor::create(const JwtProviderList& providers) {
  return std::make_unique<ExtractorImpl>(providers);
}

} // namespace JwtAuthn
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
