#include "source/extensions/filters/http/header_mutation/header_mutation.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "source/common/common/matchers.h"
#include "source/common/formatter/substitution_format_string.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/http/utility.h"

#include "absl/strings/ascii.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace HeaderMutation {

using Http::Utility::PercentEncoding;

namespace {

bool matchesAny(absl::string_view name, const std::vector<Matchers::StringMatcherPtr>& matchers) {
  return std::any_of(
      matchers.begin(), matchers.end(),
      [name](const Matchers::StringMatcherPtr& matcher) { return matcher->match(name); });
}

std::vector<Matchers::StringMatcherPtr>
createCookieMatchers(const envoy::type::matcher::v3::ListStringMatcher& list,
                     Server::Configuration::CommonFactoryContext& context) {
  std::vector<Matchers::StringMatcherPtr> matchers;
  matchers.reserve(list.patterns_size());
  for (const auto& pattern : list.patterns()) {
    matchers.push_back(std::make_unique<Matchers::StringMatcherImpl>(pattern, context));
  }
  return matchers;
}

// Returns the name of a cookie, or nullopt if the cookie has no '='. Whitespace around the name is
// not part of it (RFC 6265, section 5.2), so that "name =value" cannot bypass a removal.
std::optional<absl::string_view> cookieName(absl::string_view cookie) {
  const size_t equals_index = cookie.find('=');
  if (equals_index == absl::string_view::npos) {
    return std::nullopt;
  }
  return absl::StripAsciiWhitespace(cookie.substr(0, equals_index));
}

} // namespace

void QueryParameterMutationAppend::mutateQueryParameter(
    Http::Utility::QueryParamsMulti& params, const Formatter::Context& context,
    const StreamInfo::StreamInfo& stream_info) const {

  switch (action_) {
    PANIC_ON_PROTO_ENUM_SENTINEL_VALUES;
  case ParameterAppendProto::APPEND_IF_EXISTS_OR_ADD:
    params.add(key_, PercentEncoding::urlEncode(formatter_->format(context, stream_info)));
    return;
  case ParameterAppendProto::ADD_IF_ABSENT: {
    auto iter = params.data().find(key_);
    if (iter == params.data().end()) {
      params.add(key_, PercentEncoding::urlEncode(formatter_->format(context, stream_info)));
    }
    break;
  }
  case ParameterAppendProto::OVERWRITE_IF_EXISTS: {
    auto iter = params.data().find(key_);
    if (iter != params.data().end()) {
      params.overwrite(key_, PercentEncoding::urlEncode(formatter_->format(context, stream_info)));
    }
    break;
  }
  case ParameterAppendProto::OVERWRITE_IF_EXISTS_OR_ADD:
    params.overwrite(key_, PercentEncoding::urlEncode(formatter_->format(context, stream_info)));
    break;
  }
}

Mutations::Mutations(const MutationsProto& config,
                     Server::Configuration::GenericFactoryContext& context,
                     absl::Status& creation_status) {
  auto command_parsers_or_error =
      Formatter::SubstitutionFormatStringUtils::parseFormatters(config.formatters(), context);
  SET_AND_RETURN_IF_NOT_OK(command_parsers_or_error.status(), creation_status);
  const Formatter::CommandParserPtrVector& command_parsers = command_parsers_or_error.value();
  Server::Configuration::ServerFactoryContext& server_context = context.serverFactoryContext();

  auto request_mutations_or_error =
      HeaderMutations::create(config.request_mutations(), server_context, command_parsers);
  SET_AND_RETURN_IF_NOT_OK(request_mutations_or_error.status(), creation_status);
  request_mutations_ = std::move(request_mutations_or_error.value());

  auto response_mutations_or_error =
      HeaderMutations::create(config.response_mutations(), server_context, command_parsers);
  SET_AND_RETURN_IF_NOT_OK(response_mutations_or_error.status(), creation_status);
  response_mutations_ = std::move(response_mutations_or_error.value());

  auto response_trailers_mutations_or_error = HeaderMutations::create(
      config.response_trailers_mutations(), server_context, command_parsers);
  SET_AND_RETURN_IF_NOT_OK(response_trailers_mutations_or_error.status(), creation_status);
  response_trailers_mutations_ = std::move(response_trailers_mutations_or_error.value());

  auto request_trailers_mutations_or_error =
      HeaderMutations::create(config.request_trailers_mutations(), server_context, command_parsers);
  SET_AND_RETURN_IF_NOT_OK(request_trailers_mutations_or_error.status(), creation_status);
  request_trailers_mutations_ = std::move(request_trailers_mutations_or_error.value());

  query_query_parameter_mutations_.reserve(config.query_parameter_mutations_size());
  for (const auto& mutation : config.query_parameter_mutations()) {
    if (mutation.has_append()) {
      if (!mutation.remove().empty()) {
        creation_status =
            absl::InvalidArgumentError("Only one of 'append'/'remove can be specified.");
        return;
      }

      if (!mutation.append().has_record()) {
        creation_status = absl::InvalidArgumentError("No record specified for append mutation.");
        return;
      }
      if (!mutation.append().record().value().has_string_value()) {
        creation_status =
            absl::InvalidArgumentError("Only string value is allowed for record value.");
        return;
      }

      auto value_or_error = Formatter::FormatterImpl::create(
          mutation.append().record().value().string_value(), true, command_parsers);
      SET_AND_RETURN_IF_NOT_OK(value_or_error.status(), creation_status);
      query_query_parameter_mutations_.emplace_back(std::make_unique<QueryParameterMutationAppend>(
          mutation.append().record().key(), std::move(value_or_error.value()),
          mutation.append().action()));

    } else if (!mutation.remove().empty()) {
      query_query_parameter_mutations_.emplace_back(
          std::make_unique<QueryParameterMutationRemove>(mutation.remove()));
    } else {
      creation_status = absl::InvalidArgumentError("One of 'append'/'remove' must be specified.");
      return;
    }
  }

  allowed_cookies_ =
      createCookieMatchers(config.request_cookie_rules().allowed_cookies(), server_context);
  disallowed_cookies_ =
      createCookieMatchers(config.request_cookie_rules().disallowed_cookies(), server_context);
}

bool Mutations::shouldKeepCookie(absl::string_view cookie) const {
  const std::optional<absl::string_view> name = cookieName(cookie);
  if (!name.has_value()) {
    // Parsers disagree on an entry without '=': some read it as a name with an empty value. Its
    // whole text is therefore checked against the disallowed list, and it is never allowed.
    return allowed_cookies_.empty() && !matchesAny(cookie, disallowed_cookies_);
  }
  // A cookie that matches both lists is removed.
  if (matchesAny(*name, disallowed_cookies_)) {
    return false;
  }
  return allowed_cookies_.empty() || matchesAny(*name, allowed_cookies_);
}

bool Mutations::removesAnyCookie(const Http::HeaderMap::GetResult& cookie_headers) const {
  for (size_t i = 0; i < cookie_headers.size(); i++) {
    for (absl::string_view cookie :
         absl::StrSplit(cookie_headers[i]->value().getStringView(), ';')) {
      cookie = absl::StripAsciiWhitespace(cookie);
      if (!cookie.empty() && !shouldKeepCookie(cookie)) {
        return true;
      }
    }
  }
  return false;
}

void Mutations::mutateRequestCookies(Http::RequestHeaderMap& headers) const {
  if (allowed_cookies_.empty() && disallowed_cookies_.empty()) {
    return;
  }
  const Http::HeaderMap::GetResult cookie_headers = headers.get(Http::Headers::get().Cookie);
  // Rewrite the headers only if a cookie is removed.
  if (!removesAnyCookie(cookie_headers)) {
    return;
  }

  // Http::Utility::removeCookieValue() is not used because it always rewrites the header, merges
  // multiple headers into one, unquotes values and drops entries that have no '='. Here one header
  // is kept per original header, and only the separators and the whitespace around each cookie
  // change. The rewritten headers are added after the other request headers.
  std::vector<std::string> new_values;
  new_values.reserve(cookie_headers.size());
  for (size_t i = 0; i < cookie_headers.size(); i++) {
    std::vector<absl::string_view> kept;
    for (absl::string_view cookie :
         absl::StrSplit(cookie_headers[i]->value().getStringView(), ';')) {
      cookie = absl::StripAsciiWhitespace(cookie);
      if (!cookie.empty() && shouldKeepCookie(cookie)) {
        kept.push_back(cookie);
      }
    }
    new_values.push_back(absl::StrJoin(kept, "; "));
  }

  headers.remove(Http::Headers::get().Cookie);
  for (const std::string& value : new_values) {
    if (!value.empty()) {
      headers.addCopy(Http::Headers::get().Cookie, value);
    }
  }
}

void Mutations::mutateRequestHeaders(Http::RequestHeaderMap& headers,
                                     const Formatter::Context& context,
                                     const StreamInfo::StreamInfo& stream_info) const {
  request_mutations_->evaluateHeaders(headers, context, stream_info);
  mutateRequestCookies(headers);

  if (query_query_parameter_mutations_.empty() || headers.Path() == nullptr) {
    return;
  }

  // Mutate query parameters. Parse without percent-decoding so that parameters this filter
  // does not touch are re-serialized byte-for-byte; values added by mutations are URL-encoded
  // when they are stored. Decoding the parameters and then re-serializing them with
  // replaceQueryString() would emit characters such as '&' and '#' unescaped, which lets a
  // crafted query string split itself into extra parameters or move content into the fragment
  // (the same decoded-query round-trip injection addressed for the JWT extractor's query
  // parameter removal). This mirrors ext_authz, which also parses the query string raw and
  // URL-encodes only the values it sets.
  Http::Utility::QueryParamsMulti params =
      Http::Utility::QueryParamsMulti::parseQueryString(headers.getPathValue());
  for (const auto& mutation : query_query_parameter_mutations_) {
    mutation->mutateQueryParameter(params, context, stream_info);
  }
  headers.setPath(params.replaceQueryString(headers.Path()->value()));
}

void Mutations::mutateResponseHeaders(Http::ResponseHeaderMap& headers,
                                      const Formatter::Context& context,
                                      const StreamInfo::StreamInfo& stream_info) const {
  response_mutations_->evaluateHeaders(headers, context, stream_info);
}

void Mutations::mutateResponseTrailers(Http::ResponseTrailerMap& trailers,
                                       const Formatter::Context& context,
                                       const StreamInfo::StreamInfo& stream_info) const {
  response_trailers_mutations_->evaluateHeaders(trailers, context, stream_info);
}

void Mutations::mutateRequestTrailers(Http::RequestTrailerMap& trailers,
                                      const Formatter::Context& context,
                                      const StreamInfo::StreamInfo& stream_info) const {
  request_trailers_mutations_->evaluateHeaders(trailers, context, stream_info);
}

PerRouteHeaderMutation::PerRouteHeaderMutation(
    const PerRouteProtoConfig& config, Server::Configuration::GenericFactoryContext& context,
    absl::Status& creation_status)
    : mutations_(config.mutations(), context, creation_status) {}

HeaderMutationConfig::HeaderMutationConfig(const ProtoConfig& config,
                                           Server::Configuration::GenericFactoryContext& context,
                                           absl::Status& creation_status)
    : mutations_(config.mutations(), context, creation_status),
      most_specific_header_mutations_wins_(config.most_specific_header_mutations_wins()) {}

void HeaderMutation::maybeInitializeRouteConfigs(Http::StreamFilterCallbacks* callbacks) {
  // Ensure that route configs are initialized only once and the same route configs are used
  // for both decoding and encoding paths.
  // An independent flag is used to ensure even at the case where the route configs is empty,
  // we still won't try to initialize it again.
  if (route_configs_initialized_) {
    return;
  }
  route_configs_initialized_ = true;

  // Traverse through all route configs to retrieve all available header mutations.
  // `getAllPerFilterConfig` returns in ascending order of specificity (i.e., route table
  // first, then virtual host, then per route).
  route_configs_ = Http::Utility::getAllPerFilterConfig<PerRouteHeaderMutation>(callbacks);

  // The order of returned route configs is route table first, then virtual host, then
  // per route. That means the per route configs will be evaluated at the end and will
  // override the more general virtual host and route table configs.
  //
  // So, if most_specific_header_mutations_wins is false, we need to reverse the order
  // of route configs.
  if (!config_->mostSpecificHeaderMutationsWins()) {
    std::reverse(route_configs_.begin(), route_configs_.end());
  }
}

Http::FilterHeadersStatus HeaderMutation::decodeHeaders(Http::RequestHeaderMap& headers, bool) {
  const Formatter::Context context{&headers, {}, {}, {}, {}, &decoder_callbacks_->activeSpan()};
  config_->mutations().mutateRequestHeaders(headers, context, decoder_callbacks_->streamInfo());

  maybeInitializeRouteConfigs(decoder_callbacks_);

  for (const PerRouteHeaderMutation& route_config : route_configs_) {
    route_config.mutations().mutateRequestHeaders(headers, context,
                                                  decoder_callbacks_->streamInfo());
  }

  return Http::FilterHeadersStatus::Continue;
}

Http::FilterHeadersStatus HeaderMutation::encodeHeaders(Http::ResponseHeaderMap& headers, bool) {
  Formatter::Context context{encoder_callbacks_->requestHeaders().ptr(), &headers, {}, {}, {},
                             &encoder_callbacks_->activeSpan()};
  config_->mutations().mutateResponseHeaders(headers, context, encoder_callbacks_->streamInfo());

  // Note if the filter before this one has send local reply then the decodeHeaders() will not be
  // be called and the route config will not be initialized. Try it again here and it will be
  // no-op if already initialized.
  maybeInitializeRouteConfigs(encoder_callbacks_);

  for (const PerRouteHeaderMutation& route_config : route_configs_) {
    route_config.mutations().mutateResponseHeaders(headers, context,
                                                   encoder_callbacks_->streamInfo());
  }

  return Http::FilterHeadersStatus::Continue;
}

Http::FilterTrailersStatus HeaderMutation::encodeTrailers(Http::ResponseTrailerMap& trailers) {
  Formatter::Context context{encoder_callbacks_->requestHeaders().ptr(),
                             encoder_callbacks_->responseHeaders().ptr(),
                             &trailers,
                             {},
                             {},
                             &encoder_callbacks_->activeSpan()};
  config_->mutations().mutateResponseTrailers(trailers, context, encoder_callbacks_->streamInfo());

  maybeInitializeRouteConfigs(encoder_callbacks_);

  for (const PerRouteHeaderMutation& route_config : route_configs_) {
    route_config.mutations().mutateResponseTrailers(trailers, context,
                                                    encoder_callbacks_->streamInfo());
  }
  return Http::FilterTrailersStatus::Continue;
}

Http::FilterTrailersStatus HeaderMutation::decodeTrailers(Http::RequestTrailerMap& trailers) {
  // TODO(davinci26): if `Context` supports request trailers we can also pass the
  // trailers to the context so we can support substitutions from other trailers.
  Formatter::Context context{decoder_callbacks_->requestHeaders().ptr(), {}, {}, {}, {},
                             &decoder_callbacks_->activeSpan()};
  config_->mutations().mutateRequestTrailers(trailers, context, decoder_callbacks_->streamInfo());

  maybeInitializeRouteConfigs(decoder_callbacks_);

  for (const PerRouteHeaderMutation& route_config : route_configs_) {
    route_config.mutations().mutateRequestTrailers(trailers, context,
                                                   decoder_callbacks_->streamInfo());
  }
  return Http::FilterTrailersStatus::Continue;
}

} // namespace HeaderMutation
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
