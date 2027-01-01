#include "source/extensions/filters/http/compressor/compressor_filter.h"

#include <cstdint>
#include <optional>

#include "envoy/compression/compressor/config.h"
#include "envoy/http/filter.h"
#include "envoy/registry/registry.h"
#include "envoy/stream_info/filter_state.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/config/utility.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/http/utility.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/runtime/runtime_features.h"

#include "absl/container/flat_hash_set.h"
#include "absl/container/inlined_vector.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Compressor {

namespace {

using envoy::extensions::filters::http::compressor::v3::CompressorPerRoute;

Http::RegisterCustomInlineHeader<Http::CustomInlineHeaderRegistry::Type::RequestHeaders>
    accept_encoding_handle(Http::CustomHeaders::get().AcceptEncoding);
Http::RegisterCustomInlineHeader<Http::CustomInlineHeaderRegistry::Type::ResponseHeaders>
    cache_control_handle(Http::CustomHeaders::get().CacheControl);
Http::RegisterCustomInlineHeader<Http::CustomInlineHeaderRegistry::Type::ResponseHeaders>
    etag_handle(Http::CustomHeaders::get().Etag);
Http::RegisterCustomInlineHeader<Http::CustomInlineHeaderRegistry::Type::ResponseHeaders>
    vary_handle(Http::CustomHeaders::get().Vary);
Http::RegisterCustomInlineHeader<Http::CustomInlineHeaderRegistry::Type::RequestHeaders>
    request_content_encoding_handle(Http::CustomHeaders::get().ContentEncoding);
Http::RegisterCustomInlineHeader<Http::CustomInlineHeaderRegistry::Type::ResponseHeaders>
    response_content_encoding_handle(Http::CustomHeaders::get().ContentEncoding);

// True when the ETag uses the weak form (RFC 7232): ``W/`` prefix, case-insensitive on ``W``.
bool isWeakEtag(absl::string_view value) {
  return value.length() >= 2 && (value[0] == 'w' || value[0] == 'W') && value[1] == '/';
}

// Default minimum length of an upstream response that allows compression.
const uint64_t DefaultMinimumContentLength = 30;

// Default content types will be used if any is provided by the user.
const std::vector<std::string>& defaultContentEncoding() {
  CONSTRUCT_ON_FIRST_USE(std::vector<std::string>, {"text/html",
                                                    "text/plain",
                                                    "text/css",
                                                    "application/javascript",
                                                    "application/x-javascript",
                                                    "text/javascript",
                                                    "text/x-javascript",
                                                    "text/ecmascript",
                                                    "text/js",
                                                    "text/jscript",
                                                    "text/x-js",
                                                    "application/ecmascript",
                                                    "application/x-json",
                                                    "application/xml",
                                                    "application/json",
                                                    "image/svg+xml",
                                                    "text/xml",
                                                    "application/xhtml+xml",
                                                    "application/grpc-web",
                                                    "application/grpc-web+proto"});
}

// List of CompressorFilterConfig objects registered for a stream.
struct CompressorRegistry : public StreamInfo::FilterState::Object {
  absl::InlinedVector<CompressorFilterConfigSharedPtr, 2> filter_configs_;
};

// Key to per stream CompressorRegistry objects.
const std::string& compressorRegistryKey() { CONSTRUCT_ON_FIRST_USE(std::string, "compressors"); }

void compressAndUpdateStats(const Compression::Compressor::CompressorPtr& compressor,
                            const CompressorStats& stats, Buffer::Instance& data, bool end_stream) {
  ASSERT(compressor != nullptr);
  stats.total_uncompressed_bytes_.add(data.length());
  compressor->compress(data, end_stream ? Envoy::Compression::Compressor::State::Finish
                                        : Envoy::Compression::Compressor::State::Flush);
  stats.total_compressed_bytes_.add(data.length());
}

} // namespace

CompressorFilterConfig::DirectionConfig::DirectionConfig(
    const envoy::extensions::filters::http::compressor::v3::Compressor::CommonDirectionConfig&
        proto_config,
    const std::string& stats_prefix, Stats::Scope& scope, Runtime::Loader& runtime,
    Server::Configuration::CommonFactoryContext& context)
    : compression_enabled_(proto_config.enabled(), runtime),
      min_content_length_{contentLengthUint(proto_config.min_content_length().value())},
      content_type_matchers_(contentTypeMatcherList(proto_config.content_type(),
                                                    proto_config.content_type_matcher(), context)),
      stats_{generateStats(stats_prefix, scope)} {}

std::vector<Matchers::StringMatcherPtr>
CompressorFilterConfig::DirectionConfig::contentTypeMatcherList(
    const Protobuf::RepeatedPtrField<std::string>& content_types,
    const Protobuf::RepeatedPtrField<envoy::type::matcher::v3::StringMatcher>& matchers,
    Server::Configuration::CommonFactoryContext& context) {
  std::vector<Matchers::StringMatcherPtr> list;

  const bool has_matchers = !matchers.empty();
  const bool has_legacy_types = !content_types.empty();

  // If both are set, log a warning and let the new content_type_matcher take precedence
  if (has_matchers && has_legacy_types) {
    ENVOY_LOG_MISC(warn, "Both content_type and content_type_matcher are specified. "
                         "content_type_matcher takes precedence.");
  }

  // Populate from content_type_matcher if present
  if (has_matchers) {
    list.reserve(matchers.size());
    for (const auto& matcher : matchers) {
      list.push_back(std::make_unique<Matchers::StringMatcherImpl>(matcher, context));
    }
  }

  // Fall back to legacy content_type strings converted into exact matchers
  else if (has_legacy_types) {
    list.reserve(content_types.size());
    for (const auto& type : content_types) {
      envoy::type::matcher::v3::StringMatcher matcher;
      matcher.set_exact(type);
      matcher.set_ignore_case(true);
      list.push_back(std::make_unique<Matchers::StringMatcherImpl>(matcher, context));
    }
  }

  // If both are empty, use default content types as exact matchers
  else {
    const auto& default_content_encodings = defaultContentEncoding();
    list.reserve(default_content_encodings.size());
    for (const auto& type : default_content_encodings) {
      envoy::type::matcher::v3::StringMatcher matcher;
      matcher.set_exact(type);
      matcher.set_ignore_case(true);
      list.push_back(std::make_unique<Matchers::StringMatcherImpl>(matcher, context));
    }
  }

  return list;
}

CompressorFilterConfig::CompressorFilterConfig(
    const envoy::extensions::filters::http::compressor::v3::Compressor& proto_config,
    const std::string& stats_prefix, Stats::Scope& scope, Runtime::Loader& runtime,
    Compression::Compressor::CompressorFactoryPtr compressor_factory,
    Server::Configuration::CommonFactoryContext& context)
    : common_stats_prefix_(fmt::format("{}compressor.{}.{}", stats_prefix,
                                       proto_config.compressor_library().name(),
                                       compressor_factory->statsPrefix())),
      request_direction_config_(proto_config, common_stats_prefix_, scope, runtime, context),
      response_direction_config_(proto_config, common_stats_prefix_, scope, runtime, context),
      content_encoding_(compressor_factory->contentEncoding()),
      compressor_factory_(std::move(compressor_factory)),
      choose_first_(proto_config.choose_first()) {}

uint32_t CompressorFilterConfig::DirectionConfig::contentLengthUint(Protobuf::uint32 length) {
  return length > 0 ? length : DefaultMinimumContentLength;
}

CompressorFilterConfig::RequestDirectionConfig::RequestDirectionConfig(
    const envoy::extensions::filters::http::compressor::v3::Compressor& proto_config,
    const std::string& stats_prefix, Stats::Scope& scope, Runtime::Loader& runtime,
    Server::Configuration::CommonFactoryContext& context)
    : DirectionConfig(proto_config.request_direction_config().common_config(),
                      stats_prefix + "request.", scope, runtime, context),
      is_set_{proto_config.has_request_direction_config()} {}

absl::flat_hash_set<uint32_t>
uncompressibleResponseCodesSet(const Protobuf::RepeatedField<uint32_t>& codes) {
  return {codes.begin(), codes.end()};
}

CompressorFilterConfig::ResponseDirectionConfig::ResponseDirectionConfig(
    const envoy::extensions::filters::http::compressor::v3::Compressor& proto_config,
    const std::string& stats_prefix, Stats::Scope& scope, Runtime::Loader& runtime,
    Server::Configuration::CommonFactoryContext& context)
    : DirectionConfig(commonConfig(proto_config),
                      proto_config.has_response_direction_config() ? stats_prefix + "response."
                                                                   : stats_prefix,
                      scope, runtime, context),
      disable_on_etag_header_(
          proto_config.has_response_direction_config()
              ? proto_config.response_direction_config().disable_on_etag_header()
              : proto_config.disable_on_etag_header()),
      weaken_etag_on_compress_(proto_config.response_direction_config().weaken_etag_on_compress()),
      disable_on_local_reply_(proto_config.response_direction_config().disable_on_local_reply()),
      remove_accept_encoding_header_(
          proto_config.has_response_direction_config()
              ? proto_config.response_direction_config().remove_accept_encoding_header()
              : proto_config.remove_accept_encoding_header()),
      status_header_enabled_(proto_config.response_direction_config().status_header_enabled()),
      uncompressible_response_codes_(uncompressibleResponseCodesSet(
          proto_config.response_direction_config().uncompressible_response_codes())),
      response_stats_{generateResponseStats(stats_prefix, scope)} {}

const envoy::extensions::filters::http::compressor::v3::Compressor::CommonDirectionConfig
CompressorFilterConfig::ResponseDirectionConfig::commonConfig(
    const envoy::extensions::filters::http::compressor::v3::Compressor& proto_config) {
  if (proto_config.has_response_direction_config()) {
    return proto_config.response_direction_config().common_config();
  }
  envoy::extensions::filters::http::compressor::v3::Compressor::CommonDirectionConfig config = {};
  if (proto_config.has_content_length()) {
    config.set_allocated_min_content_length(
        // According to
        // https://developers.google.com/protocol-buffers/docs/reference/cpp-generated#embeddedmessage
        // the message Compressor takes ownership of the allocated Protobuf::Uint32Value object.
        new Protobuf::UInt32Value(proto_config.content_length()));
  }
  // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
  for (const std::string& ctype : proto_config.content_type()) {
    config.add_content_type(ctype);
  }
  config.set_allocated_enabled(
      // According to
      // https://developers.google.com/protocol-buffers/docs/reference/cpp-generated#embeddedmessage
      // the message Compressor takes ownership of the allocated Protobuf::Uint32Value object.
      new envoy::config::core::v3::RuntimeFeatureFlag(proto_config.runtime_enabled()));
  // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
  return config;
}

Envoy::Compression::Compressor::CompressorPtr CompressorFilterConfig::makeCompressor() {
  return compressor_factory_->createCompressor();
}

CompressorFilter::CompressorFilter(const CompressorFilterConfigSharedPtr config)
    : config_(std::move(config)) {}
void CompressorFilter::initPerRouteConfig() {
  if (decoder_callbacks_ == nullptr || per_route_config_ != nullptr) {
    return;
  }
  per_route_config_ =
      Http::Utility::resolveMostSpecificPerFilterConfig<CompressorPerRouteFilterConfig>(
          decoder_callbacks_);
}

CompressorPerRouteFilterConfig::CompressorPerRouteFilterConfig(
    const envoy::extensions::filters::http::compressor::v3::CompressorPerRoute& config,
    Server::Configuration::GenericFactoryContext& context) {
  switch (config.override_case()) {
  case CompressorPerRoute::kDisabled:
    response_compression_enabled_ = false;
    break;
  case CompressorPerRoute::kOverrides:
    if (config.overrides().has_response_direction_config()) {
      // The presence of an empty `response_direction_config` must enable response compression, just
      // as its presence in `Compressor` would. As fields are added, this must remain true.
      // Consequently, if `response_direction_config.common_direction_config.enabled` ever gets
      // added, its absence must enable compression.
      response_compression_enabled_ = true;
      if (config.overrides().response_direction_config().has_remove_accept_encoding_header()) {
        remove_accept_encoding_header_ =
            config.overrides().response_direction_config().remove_accept_encoding_header().value();
      }
    }

    // Handle per-route compressor library configuration.
    // Note: Validation of the compressor library type is done in config.cc before this
    // constructor is called, so we can assume the factory exists.
    if (config.overrides().has_compressor_library()) {
      const std::string type{TypeUtil::typeUrlToDescriptorFullName(
          config.overrides().compressor_library().typed_config().type_url())};
      Compression::Compressor::NamedCompressorLibraryConfigFactory* const config_factory =
          Registry::FactoryRegistry<
              Compression::Compressor::NamedCompressorLibraryConfigFactory>::getFactoryByType(type);
      ASSERT(config_factory != nullptr,
             "Compressor library type should have been validated in config.cc");
      ProtobufTypes::MessagePtr message = Config::Utility::translateAnyToFactoryConfig(
          config.overrides().compressor_library().typed_config(),
          context.messageValidationVisitor(), *config_factory);
      compressor_factory_ = config_factory->createCompressorFactoryFromProto(*message, context);
    }
    break;
  case CompressorPerRoute::OVERRIDE_NOT_SET:
    // This can't happen, because the `override` oneof has a `validate.required` PGV constraint,
    // which is checked in `CommonFactoryBase::createRouteSpecificFilterConfig`.
    PANIC_DUE_TO_CORRUPT_ENUM;
  }
}

Http::FilterHeadersStatus CompressorFilter::decodeHeaders(Http::RequestHeaderMap& headers,
                                                          bool end_stream) {
  const Http::HeaderEntry* accept_encoding = headers.getInline(accept_encoding_handle.handle());
  if (accept_encoding != nullptr) {
    // Capture the value of the "Accept-Encoding" request header to use it later when making
    // decision on compressing the corresponding HTTP response.
    accept_encoding_.emplace(accept_encoding->value().getStringView());
  }

  // Ensure per-route configuration is initialized only once for this stream.
  if (per_route_config_ == nullptr) {
    initPerRouteConfig();
  }

  const auto& response_config = config_->responseDirectionConfig();
  if (compressionEnabled(response_config, per_route_config_) &&
      removeAcceptEncodingHeader(response_config, per_route_config_)) {
    headers.removeInline(accept_encoding_handle.handle());
  }

  const auto& request_config = config_->requestDirectionConfig();

  if (!end_stream && request_config.compressionEnabled() && !Http::Utility::isUpgrade(headers) &&
      request_config.isMinimumContentLength(headers) &&
      request_config.isContentTypeAllowed(headers) &&
      !headers.getInline(request_content_encoding_handle.handle()) &&
      isTransferEncodingAllowed(headers)) {
    if (headers.ContentLength() == nullptr &&
        Runtime::runtimeFeatureEnabled("envoy.reloadable_features.compressor_skip_empty_body")) {
      pending_request_headers_ = &headers;
      return Http::FilterHeadersStatus::StopIteration;
    }
    startRequestCompression(headers);
  } else {
    request_config.stats().not_compressed_.inc();
  }

  return Http::FilterHeadersStatus::Continue;
}

Http::FilterDataStatus CompressorFilter::decodeData(Buffer::Instance& data, bool end_stream) {
  if (pending_request_headers_ != nullptr) {
    if (data.length() == 0 && !end_stream) {
      return Http::FilterDataStatus::StopIterationNoBuffer;
    }
    if (data.length() > 0) {
      startRequestCompression(*pending_request_headers_);
    } else {
      config_->requestDirectionConfig().stats().not_compressed_.inc();
    }
    pending_request_headers_ = nullptr;
  }
  if (request_compressor_ != nullptr) {
    compressAndUpdateStats(request_compressor_, config_->requestDirectionConfig().stats(), data,
                           end_stream);
  }
  return Http::FilterDataStatus::Continue;
}

Http::FilterTrailersStatus CompressorFilter::decodeTrailers(Http::RequestTrailerMap&) {
  if (pending_request_headers_ != nullptr) {
    config_->requestDirectionConfig().stats().not_compressed_.inc();
    pending_request_headers_ = nullptr;
  }
  if (request_compressor_ != nullptr) {
    Buffer::OwnedImpl empty_buffer;
    // The presence of trailers means the stream is ended, but decodeData()
    // is never called with end_stream=true, thus let the compression library know
    // that the stream is ended.
    compressAndUpdateStats(request_compressor_, config_->requestDirectionConfig().stats(),
                           empty_buffer, true);
    decoder_callbacks_->addDecodedData(empty_buffer, true);
  }
  return Http::FilterTrailersStatus::Continue;
}

void CompressorFilter::setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks& callbacks) {
  decoder_callbacks_ = &callbacks;

  absl::string_view key = compressorRegistryKey();
  // To properly handle the cases where the decision on instantiating a compressor depends on
  // the presence of other compression filters in the chain the filters need to be aware of each
  // other. This is achieved by exploiting per-request data objects StreamInfo::FilterState: upon
  // setting up a CompressorFilter, the new instance registers itself in the filter state. Then in
  // the method isAcceptEncodingAllowed() the first filter is making a decision which encoder needs
  // to be used for a request, with e.g. "Accept-Encoding: deflate;q=0.75, gzip;q=0.5", and caches
  // it in the state. All other compression filters in the sequence use the cached decision.
  const StreamInfo::FilterStateSharedPtr& filter_state = streamInfo().filterState();
  if (auto registry = filter_state->getDataMutable<CompressorRegistry>(key); registry != nullptr) {
    registry->filter_configs_.push_back(config_);
  } else {
    auto registry_ptr = std::make_unique<CompressorRegistry>();
    registry_ptr->filter_configs_.push_back(config_);
    filter_state->setData(key, std::move(registry_ptr));
  }
}

bool isResponseCodeCompressible(const Http::ResponseHeaderMap& headers,
                                const CompressorFilterConfig::ResponseDirectionConfig& config) {
  if (config.areAllResponseCodesCompressible()) {
    return true;
  }

  std::optional<uint64_t> response_code = Http::Utility::getResponseStatusOrNullopt(headers);
  if (!response_code.has_value()) {
    return true;
  }

  return config.isResponseCodeCompressible(response_code.value());
}

Http::LocalErrorStatus CompressorFilter::onLocalReply(const LocalReplyData&) {
  is_local_reply_ = true;
  return Http::LocalErrorStatus::Continue;
}

Http::FilterHeadersStatus CompressorFilter::encodeHeaders(Http::ResponseHeaderMap& headers,
                                                          bool end_stream) {
  const auto& config = config_->responseDirectionConfig();
  // Return early before eligibility checks, Vary insertion, and status header stamping.
  if (config.disableOnLocalReply() && isLocalReply()) {
    config.stats().not_compressed_.inc();
    return Http::FilterHeadersStatus::Continue;
  }

  // Ensure per-route config is initialized for encoder path as well.
  if (per_route_config_ == nullptr) {
    initPerRouteConfig();
  }

  if (config.statusHeaderEnabled()) {
    return encodeHeadersWithStatusHeader(headers, end_stream, config, per_route_config_);
  }

  // This is used to decide whether stats for accept-encoding header should be touched.
  const bool isEnabledAndContentLengthBigEnough =
      compressionEnabled(config, per_route_config_) && config.isMinimumContentLength(headers);

  const bool isCompressible =
      isEnabledAndContentLengthBigEnough && !Http::Utility::isUpgrade(headers) &&
      config.isContentTypeAllowed(headers) && !hasCacheControlNoTransform(headers) &&
      checkIsEtagAllowedLogResponseStats(headers) &&
      !headers.getInline(response_content_encoding_handle.handle()) &&
      isResponseCodeCompressible(headers, config);
  if (!end_stream && isAcceptEncodingAllowed(isEnabledAndContentLengthBigEnough, headers) &&
      isCompressible && isTransferEncodingAllowed(headers)) {
    if (headers.ContentLength() == nullptr &&
        Runtime::runtimeFeatureEnabled("envoy.reloadable_features.compressor_skip_empty_body")) {
      pending_response_headers_ = &headers;
      insertVaryHeader(headers);
      return Http::FilterHeadersStatus::StopIteration;
    }
    startResponseCompression(headers);
  } else {
    config.stats().not_compressed_.inc();
  }

  // Even if we decided not to compress due to incompatible Accept-Encoding value,
  // the Vary header would need to be inserted to let a caching proxy in front of Envoy
  // know that the requested resource still can be served with compression applied.
  if (isCompressible) {
    insertVaryHeader(headers);
  }

  return Http::FilterHeadersStatus::Continue;
}

Http::FilterHeadersStatus CompressorFilter::encodeHeadersWithStatusHeader(
    Http::ResponseHeaderMap& headers, bool end_stream,
    const CompressorFilterConfig::ResponseDirectionConfig& config,
    const CompressorPerRouteFilterConfig* per_route_config) {
  const bool meets_base_compression_preconditions =
      compressionEnabled(config, per_route_config) && !Http::Utility::isUpgrade(headers) &&
      !hasCacheControlNoTransform(headers) &&
      !headers.getInline(response_content_encoding_handle.handle());

  const bool is_compressible = meets_base_compression_preconditions &&
                               config.isMinimumContentLength(headers) &&
                               config.isContentTypeAllowed(headers) && isEtagAllowed(headers) &&
                               isResponseCodeCompressible(headers, config);

  // Even if we decide not to compress due to incompatible Accept-Encoding value,
  // the Vary header should be inserted to let a caching proxy in front of Envoy
  // know that the requested resource still can be served with compression applied.
  if (is_compressible) {
    insertVaryHeader(headers);
  }

  if (end_stream || !meets_base_compression_preconditions || !isTransferEncodingAllowed(headers) ||
      !compressionEnabled(config, per_route_config)) {
    config.stats().not_compressed_.inc();
    return Http::FilterHeadersStatus::Continue;
  }

  if (!config.isMinimumContentLength(headers)) {
    insertEnvoyCompressionStatusHeader(
        headers, getContentEncoding(),
        Http::Headers::get().EnvoyCompressionStatusValues.ContentLengthTooSmall);
    config.stats().not_compressed_.inc();
    return Http::FilterHeadersStatus::Continue;
  }

  if (!config.isContentTypeAllowed(headers)) {
    insertEnvoyCompressionStatusHeader(
        headers, getContentEncoding(),
        Http::Headers::get().EnvoyCompressionStatusValues.ContentTypeNotAllowed);
    config.stats().not_compressed_.inc();
    return Http::FilterHeadersStatus::Continue;
  }

  if (!isEtagAllowed(headers)) {
    insertEnvoyCompressionStatusHeader(
        headers, getContentEncoding(),
        Http::Headers::get().EnvoyCompressionStatusValues.EtagNotAllowed);
    config.stats().not_compressed_.inc();
    config_->responseDirectionConfig().responseStats().not_compressed_etag_.inc();
    return Http::FilterHeadersStatus::Continue;
  }

  if (!isResponseCodeCompressible(headers, config)) {
    insertEnvoyCompressionStatusHeader(
        headers, getContentEncoding(),
        Http::Headers::get().EnvoyCompressionStatusValues.StatusCodeNotAllowed);
    config.stats().not_compressed_.inc();
    return Http::FilterHeadersStatus::Continue;
  }

  if (!isAcceptEncodingAllowed(headers)) {
    config.stats().not_compressed_.inc();
    return Http::FilterHeadersStatus::Continue;
  }

  if (headers.ContentLength() == nullptr &&
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.compressor_skip_empty_body")) {
    pending_response_headers_ = &headers;
    return Http::FilterHeadersStatus::StopIteration;
  }
  startResponseCompression(headers);
  return Http::FilterHeadersStatus::Continue;
}

void CompressorFilter::startRequestCompression(Http::RequestHeaderMap& headers) {
  headers.removeContentLength();
  headers.setInline(request_content_encoding_handle.handle(), getContentEncoding());
  config_->requestDirectionConfig().stats().compressed_.inc();
  request_compressor_ = getCompressorFactory().createCompressor();
}

void CompressorFilter::startResponseCompression(Http::ResponseHeaderMap& headers) {
  const auto& config = config_->responseDirectionConfig();
  if (config.weakenEtagOnCompress()) {
    weakenEtagHeader(headers);
  } else {
    sanitizeEtagHeader(headers);
  }
  const std::string content_length(headers.getContentLengthValue());
  headers.removeContentLength();
  headers.setInline(response_content_encoding_handle.handle(), getContentEncoding());
  config.stats().compressed_.inc();
  response_compressor_ = config.statusHeaderEnabled() ? config_->makeCompressor()
                                                      : getCompressorFactory().createCompressor();
  if (config.statusHeaderEnabled()) {
    insertEnvoyCompressionStatusHeader(headers, getContentEncoding(),
                                       Http::Headers::get().EnvoyCompressionStatusValues.Compressed,
                                       content_length);
  }
}

Http::FilterDataStatus CompressorFilter::encodeData(Buffer::Instance& data, bool end_stream) {
  if (pending_response_headers_ != nullptr) {
    if (data.length() == 0 && !end_stream) {
      return Http::FilterDataStatus::StopIterationNoBuffer;
    }
    if (data.length() > 0) {
      startResponseCompression(*pending_response_headers_);
    } else {
      config_->responseDirectionConfig().stats().not_compressed_.inc();
    }
    pending_response_headers_ = nullptr;
  }
  if (response_compressor_ != nullptr) {
    compressAndUpdateStats(response_compressor_, config_->responseDirectionConfig().stats(), data,
                           end_stream);
  }
  return Http::FilterDataStatus::Continue;
}

Http::FilterTrailersStatus CompressorFilter::encodeTrailers(Http::ResponseTrailerMap&) {
  if (pending_response_headers_ != nullptr) {
    config_->responseDirectionConfig().stats().not_compressed_.inc();
    pending_response_headers_ = nullptr;
  }
  if (response_compressor_ != nullptr) {
    Buffer::OwnedImpl empty_buffer;
    // The presence of trailers means the stream is ended, but encodeData()
    // is never called with end_stream=true, thus let the compression library know
    // that the stream is ended.
    compressAndUpdateStats(response_compressor_, config_->responseDirectionConfig().stats(),
                           empty_buffer, true);
    encoder_callbacks_->addEncodedData(empty_buffer, true);
  }
  return Http::FilterTrailersStatus::Continue;
}

bool CompressorFilter::hasCacheControlNoTransform(Http::ResponseHeaderMap& headers) const {
  const Http::HeaderEntry* cache_control = headers.getInline(cache_control_handle.handle());
  if (cache_control) {
    return StringUtil::caseFindToken(cache_control->value().getStringView(), ",",
                                     Http::CustomHeaders::get().CacheControlValues.NoTransform);
  }

  return false;
}

// This function makes decision on which encoding to use for the response body and is
// supposed to be called only once per request even if there are multiple compressor
// filters in the chain. To make a decision the function needs to know what's the
// request's Accept-Encoding, the response's Content-Type and the list of compressor
// filters in the current chain.
// TODO(rojkov): add an explicit fuzzer for chooseEncoding().
std::unique_ptr<CompressorFilter::EncodingDecision>
CompressorFilter::chooseEncoding(const Http::ResponseHeaderMap& headers) const {
  using EncPair = std::pair<absl::string_view, float>; // pair of {encoding, q_value}
  absl::InlinedVector<EncPair, 8> pairs;

  // Find all compressors enabled for the filter chain, in registration order.
  absl::InlinedVector<CompressorInChain, 4> allowed_compressors;
  const auto find_allowed = [&allowed_compressors](absl::string_view encoding) {
    return std::find_if(allowed_compressors.begin(), allowed_compressors.end(),
                        [encoding](const CompressorInChain& compressor) {
                          return compressor.content_encoding_ == encoding;
                        });
  };

  auto typed_state =
      streamInfo().filterState()->getDataReadOnly<CompressorRegistry>(compressorRegistryKey());
  ASSERT(typed_state != nullptr);

  for (const auto& filter_config : (*typed_state).filter_configs_) {
    // A compressor filter may be limited to compress certain Content-Types. If the response's
    // content type doesn't match the configured content type values or matchers, then it must be
    // excluded from the decision process.
    // For example, there are two compressor filters in the chain e.g. "gzip" and "deflate".
    // "gzip" is configured to compress only "text/html" and "deflate" is configured to compress
    // only "application/javascript". Then comes a request with Accept-Encoding header
    // "gzip;q=1,deflate;q=.5". The corresponding response content type is "application/javascript".
    // If "gzip" is not excluded from the decision process then it will take precedence over
    // "deflate" and the resulting response won't be compressed at all.
    if (!filter_config->responseDirectionConfig().isContentTypeAllowed(headers)) {
      continue;
    }

    // Exclude compressors disabled on local replies so they do not overshadow an enabled sibling.
    if (filter_config->responseDirectionConfig().disableOnLocalReply() && isLocalReply()) {
      continue;
    }

    // There could be many compressors registered for the same content encoding, e.g. consider a
    // case when there are two gzip filters using different compression levels for different content
    // sizes. In such case we ignore duplicates (or different filters for the same encoding)
    // registered last. The current filter uses its per-route content encoding if available.
    const std::string& content_encoding = filter_config.get() == config_.get()
                                              ? getContentEncoding()
                                              : filter_config->contentEncoding();
    if (find_allowed(content_encoding) == allowed_compressors.end()) {
      allowed_compressors.push_back({content_encoding, filter_config->chooseFirst()});
    }
  }

  // Find all encodings accepted by the user agent and adjust the list of allowed compressors.
  for (const absl::string_view token : absl::StrSplit(*accept_encoding_, ',', absl::SkipEmpty())) {
    EncPair pair =
        std::make_pair(StringUtil::trim(StringUtil::cropRight(token, ";")), static_cast<float>(1));
    const auto params = StringUtil::cropLeft(token, ";");
    if (params != token) {
      const auto q_value = StringUtil::cropLeft(params, "=");
      if (q_value != params &&
          absl::EqualsIgnoreCase("q", StringUtil::trim(StringUtil::cropRight(params, "=")))) {
        auto result = absl::SimpleAtof(StringUtil::trim(q_value), &pair.second);
        if (!result) {
          // Skip not parseable q-value.
          continue;
        }
      }
    }

    pairs.push_back(pair);

    if (!pair.second) {
      // Disallow compressors with "q=0".
      // The reason why we add encodings to "pairs" even with "q=0" is that "pairs" contains
      // client's expectations and "allowed_compressors" is what Envoy can handle. Consider
      // the cases of "Accept-Encoding: gzip;q=0, deflate, *" and "Accept-Encoding: deflate, *"
      // whereas the proxy has only "gzip" configured. If we just exclude the encodings with "q=0"
      // from "pairs" then upon noticing "*" we don't know if "gzip" is acceptable by the client.
      if (const auto disallowed = find_allowed(pair.first);
          disallowed != allowed_compressors.end()) {
        allowed_compressors.erase(disallowed);
      }
    }
  }

  if (pairs.empty() || allowed_compressors.empty()) {
    // If there's no intersection between accepted encodings and the ones provided by the allowed
    // compressors, then only the "identity" encoding is acceptable.
    return std::make_unique<CompressorFilter::EncodingDecision>(
        Http::CustomHeaders::get().AcceptEncodingValues.Identity,
        CompressorFilter::EncodingDecision::HeaderStat::NotValid);
  }

  // Find intersection of encodings accepted by the user agent and provided
  // by the allowed compressors and choose the one with the highest q-value.
  EncPair choice{Http::CustomHeaders::get().AcceptEncodingValues.Identity, static_cast<float>(0)};
  for (const auto& pair : pairs) {
    const auto registered = find_allowed(pair.first);
    if (registered != allowed_compressors.end() ||
        pair.first == Http::CustomHeaders::get().AcceptEncodingValues.Identity ||
        pair.first == Http::CustomHeaders::get().AcceptEncodingValues.Wildcard) {
      if ((pair.second > choice.second) ||
          (pair.second == choice.second && registered != allowed_compressors.end() &&
           registered->choose_first_)) {
        choice = pair;
      }
    }
  }

  if (!choice.second) {
    // The value of "Accept-Encoding" must be invalid as we ended up with zero q-value.
    return std::make_unique<CompressorFilter::EncodingDecision>(
        Http::CustomHeaders::get().AcceptEncodingValues.Identity,
        CompressorFilter::EncodingDecision::HeaderStat::NotValid);
  }

  // The "identity" encoding (no compression) is always available.
  if (choice.first == Http::CustomHeaders::get().AcceptEncodingValues.Identity) {
    return std::make_unique<CompressorFilter::EncodingDecision>(
        Http::CustomHeaders::get().AcceptEncodingValues.Identity,
        CompressorFilter::EncodingDecision::HeaderStat::Identity);
  }

  // If wildcard is given then use which ever compressor is registered first.
  if (choice.first == Http::CustomHeaders::get().AcceptEncodingValues.Wildcard) {
    return std::make_unique<CompressorFilter::EncodingDecision>(
        allowed_compressors.front().content_encoding_,
        CompressorFilter::EncodingDecision::HeaderStat::Wildcard);
  }

  return std::make_unique<CompressorFilter::EncodingDecision>(
      choice.first, CompressorFilter::EncodingDecision::HeaderStat::ValidCompressor);
}

// Check if this filter was chosen to compress. Also update the filter's stat counters related to
// the Accept-Encoding header.
bool CompressorFilter::shouldCompress(const CompressorFilter::EncodingDecision& decision) const {
  const bool should_compress = absl::EqualsIgnoreCase(getContentEncoding(), decision.encoding());
  const ResponseCompressorStats& stats = config_->responseDirectionConfig().responseStats();

  switch (decision.stat()) {
  case CompressorFilter::EncodingDecision::HeaderStat::ValidCompressor:
    if (should_compress) {
      stats.header_compressor_used_.inc();
    } else {
      // Some other compressor filter in the same chain compressed the response body,
      // but not this filter.
      stats.header_compressor_overshadowed_.inc();
    }
    break;
  case CompressorFilter::EncodingDecision::HeaderStat::Identity:
    stats.header_identity_.inc();
    break;
  case CompressorFilter::EncodingDecision::HeaderStat::Wildcard:
    stats.header_wildcard_.inc();
    break;
  default:
    stats.header_not_valid_.inc();
    break;
  }

  return should_compress;
}

bool CompressorFilter::isAcceptEncodingAllowed(bool maybe_compress,
                                               const Http::ResponseHeaderMap& headers) const {
  // Return false immediately if we are not going to compress irrespective of the content of
  // accept-encoding. This way we neither need to update stats nor choose the right encoding.
  if (!maybe_compress) {
    return false;
  }
  return isAcceptEncodingAllowed(headers);
}

bool CompressorFilter::isAcceptEncodingAllowed(const Http::ResponseHeaderMap& headers) const {
  if (!accept_encoding_.has_value()) {
    config_->responseDirectionConfig().responseStats().no_accept_header_.inc();
    return false;
  }

  const absl::string_view encoding_decision_key{"encoding_decision"};

  // Check if we have already cached our decision on encoding.
  const StreamInfo::FilterStateSharedPtr& filter_state = streamInfo().filterState();
  if (auto typed_state =
          filter_state->getDataReadOnly<CompressorFilter::EncodingDecision>(encoding_decision_key);
      typed_state != nullptr) {
    return shouldCompress(*typed_state);
  }

  // No cached decision found, so decide now.
  std::unique_ptr<CompressorFilter::EncodingDecision> decision = chooseEncoding(headers);
  bool result = shouldCompress(*decision);
  filter_state->setData(encoding_decision_key, std::move(decision));
  return result;
}

bool CompressorFilterConfig::DirectionConfig::isContentTypeAllowed(
    const Http::RequestOrResponseHeaderMap& headers) const {

  // Default content types are normally always populated, but return true if empty.
  if (content_type_matchers_.empty()) {
    return true;
  }

  const Http::HeaderEntry* content_type = headers.ContentType();
  if (content_type == nullptr) {
    return true;
  }

  const absl::string_view value =
      StringUtil::trim(StringUtil::cropRight(content_type->value().getStringView(), ";"));

  // Check content_type_matcher list if populated
  for (const auto& matcher : content_type_matchers_) {
    if (matcher->match(value)) {
      return true;
    }
  }

  return false;
}

bool CompressorFilter::checkIsEtagAllowedLogResponseStats(Http::ResponseHeaderMap& headers) const {
  const bool is_etag_allowed = isEtagAllowed(headers);
  if (!is_etag_allowed) {
    config_->responseDirectionConfig().responseStats().not_compressed_etag_.inc();
  }
  return is_etag_allowed;
}

bool CompressorFilter::isEtagAllowed(Http::ResponseHeaderMap& headers) const {
  const auto& config = config_->responseDirectionConfig();
  // When both disable_on_etag_header and weaken_etag_on_compress are true, the new field
  // takes precedence so compression is applied and the ETag is weakened.
  if (config.weakenEtagOnCompress()) {
    return true;
  }
  return !(config.disableOnEtagHeader() && headers.getInline(etag_handle.handle()));
}

bool CompressorFilterConfig::ResponseDirectionConfig::areAllResponseCodesCompressible() const {
  return uncompressible_response_codes_.empty();
}

bool CompressorFilterConfig::ResponseDirectionConfig::isResponseCodeCompressible(
    uint32_t response_code) const {
  return !uncompressible_response_codes_.contains(response_code);
}

bool CompressorFilterConfig::DirectionConfig::isMinimumContentLength(
    const Http::RequestOrResponseHeaderMap& headers) const {
  const Http::HeaderEntry* content_length = headers.ContentLength();
  if (content_length != nullptr) {
    uint64_t length;
    const bool is_minimum_content_length =
        absl::SimpleAtoi(content_length->value().getStringView(), &length) &&
        length >= min_content_length_;
    if (!is_minimum_content_length) {
      stats_.content_length_too_small_.inc();
    }
    return is_minimum_content_length;
  }
  return true;
}

bool CompressorFilter::isTransferEncodingAllowed(Http::RequestOrResponseHeaderMap& headers) const {
  const Http::HeaderEntry* transfer_encoding = headers.TransferEncoding();
  if (transfer_encoding != nullptr) {
    for (absl::string_view header_value :
         StringUtil::splitToken(transfer_encoding->value().getStringView(), ",", true)) {
      const auto trimmed_value = StringUtil::trim(header_value);
      // Check if the message is already compressed with any compression encoding
      // known to Envoy.
      if (absl::EqualsIgnoreCase(trimmed_value, Http::Headers::get().TransferEncodingValues.Gzip) ||
          absl::EqualsIgnoreCase(trimmed_value,
                                 Http::Headers::get().TransferEncodingValues.Brotli) ||
          absl::EqualsIgnoreCase(trimmed_value,
                                 Http::Headers::get().TransferEncodingValues.Deflate) ||
          absl::EqualsIgnoreCase(trimmed_value,
                                 Http::Headers::get().TransferEncodingValues.Compress) ||
          absl::EqualsIgnoreCase(trimmed_value, Http::Headers::get().TransferEncodingValues.Zstd) ||
          // or with a custom non-standard compression provided by an external
          // compression library.
          absl::EqualsIgnoreCase(trimmed_value, getContentEncoding())) {
        return false;
      }
    }
  }

  return true;
}

std::string CompressorFilter::createEnvoyCompressionStatusHeaderValue(
    absl::string_view encoding_type, absl::string_view status_to_set,
    std::optional<absl::string_view> original_length) {
  const auto& constants = Http::Headers::get().EnvoyCompressionStatusValues;
  if (status_to_set == constants.Compressed && original_length.has_value()) {
    std::string original_length_part =
        absl::StrCat(constants.OriginalLengthPrefix, *original_length);
    return absl::StrJoin({encoding_type, status_to_set, original_length_part}, constants.Separator);
  }
  return absl::StrJoin({encoding_type, status_to_set}, constants.Separator);
}

void CompressorFilter::insertEnvoyCompressionStatusHeader(
    Http::ResponseHeaderMap& headers, absl::string_view encoding_type,
    absl::string_view status_to_set, std::optional<absl::string_view> original_length) {
  std::string status_value =
      createEnvoyCompressionStatusHeaderValue(encoding_type, status_to_set, original_length);
  headers.addReferenceKey(Http::Headers::get().EnvoyCompressionStatus, status_value);
}

void CompressorFilter::insertVaryHeader(Http::ResponseHeaderMap& headers) {
  const Http::HeaderEntry* vary = headers.getInline(vary_handle.handle());
  if (vary != nullptr) {
    if (!StringUtil::findToken(vary->value().getStringView(), ",",
                               Http::CustomHeaders::get().VaryValues.AcceptEncoding, true)) {
      std::string new_header;
      absl::StrAppend(&new_header, vary->value().getStringView(), ", ",
                      Http::CustomHeaders::get().VaryValues.AcceptEncoding);
      headers.setInline(vary_handle.handle(), new_header);
    }
  } else {
    headers.setReferenceInline(vary_handle.handle(),
                               Http::CustomHeaders::get().VaryValues.AcceptEncoding);
  }
}

// TODO(gsagula): It seems that every proxy has a different opinion how to handle Etag. Some
// discussions around this topic have been going on for over a decade, e.g.,
// https://bz.apache.org/bugzilla/show_bug.cgi?id=45023
// This design attempts to stay more on the safe side by preserving weak etags and removing
// the strong ones when disable_on_etag_header is false. Envoy does NOT re-write entity tags.
void CompressorFilter::sanitizeEtagHeader(Http::ResponseHeaderMap& headers) {
  const Http::HeaderEntry* etag = headers.getInline(etag_handle.handle());
  if (etag != nullptr) {
    absl::string_view value(etag->value().getStringView());
    if (!isWeakEtag(value)) {
      headers.removeInline(etag_handle.handle());
    }
  }
}

void CompressorFilter::weakenEtagHeader(Http::ResponseHeaderMap& headers) {
  const Http::HeaderEntry* etag = headers.getInline(etag_handle.handle());
  if (etag != nullptr) {
    absl::string_view value(etag->value().getStringView());
    if (!isWeakEtag(value)) {
      headers.setInline(etag_handle.handle(), absl::StrCat("W/", value));
    }
  }
}

// True if response compression is enabled.
bool CompressorFilter::compressionEnabled(
    const CompressorFilterConfig::ResponseDirectionConfig& config,
    const CompressorPerRouteFilterConfig* per_route_config) const {
  return per_route_config && per_route_config->responseCompressionEnabled().has_value()
             ? *per_route_config->responseCompressionEnabled()
             : config.compressionEnabled();
}

bool CompressorFilter::removeAcceptEncodingHeader(
    const CompressorFilterConfig::ResponseDirectionConfig& config,
    const CompressorPerRouteFilterConfig* per_route_config) const {
  return per_route_config && per_route_config->removeAcceptEncodingHeader().has_value()
             ? *per_route_config->removeAcceptEncodingHeader()
             : config.removeAcceptEncodingHeader();
}

Envoy::Compression::Compressor::CompressorFactory& CompressorFilter::getCompressorFactory() const {
  // Use cached per-route config if available.
  if (per_route_config_ && per_route_config_->compressorFactory()) {
    return const_cast<Envoy::Compression::Compressor::CompressorFactory&>(
        *per_route_config_->compressorFactory());
  }
  return const_cast<Envoy::Compression::Compressor::CompressorFactory&>(
      config_->compressorFactory());
}

const std::string& CompressorFilter::getContentEncoding() const {
  if (per_route_config_ && per_route_config_->compressorFactory()) {
    return per_route_config_->compressorFactory()->contentEncoding();
  }
  return config_->contentEncoding();
}

StreamInfo::StreamInfo& CompressorFilter::streamInfo() const {
  if (decoder_callbacks_ != nullptr && decoder_callbacks_->upstreamCallbacks().has_value()) {
    return decoder_callbacks_->upstreamCallbacks()->upstreamStreamInfo();
  }
  ASSERT(decoder_callbacks_ != nullptr);
  return decoder_callbacks_->streamInfo();
}

bool CompressorFilter::isLocalReply() const {
  // Set by onLocalReply() for direct HCM and downstream filter local replies.
  if (is_local_reply_) {
    return true;
  }
  // Set by ActiveStreamFilterBase::sendLocalReply() and copied downstream by the router; catches
  // forwarded upstream-filter and composite-wrapped local replies that bypass onLocalReply().
  if (decoder_callbacks_ != nullptr &&
      streamInfo().filterState()->hasIndexedData(StreamInfo::FilterStateIndex::LocalReplyOwner)) {
    return true;
  }
  return false;
}

} // namespace Compressor
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
