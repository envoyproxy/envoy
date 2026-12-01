#pragma once

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>

#include "envoy/http/filter.h"
#include "envoy/matcher/matcher.h"
#include "envoy/server/factory_context.h"
#include "envoy/type/matcher/v3/http_inputs.pb.h"
#include "envoy/type/matcher/v3/http_inputs.pb.validate.h"

#include "source/common/http/header_utility.h"
#include "source/common/http/path_utility.h"
#include "source/common/http/utility.h"

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Http {
namespace Matching {
/**
 * Common base class for all the header/trailer DataInputs.
 */
template <class HeaderType>
class HttpHeadersDataInputBase : public Matcher::DataInput<HttpMatchingData> {
public:
  explicit HttpHeadersDataInputBase(const std::string& name) : name_(name) {}

  virtual OptRef<const HeaderType> headerMap(const HttpMatchingData& data) const PURE;

  Matcher::DataInputGetResult get(const HttpMatchingData& data) const override {
    const OptRef<const HeaderType> maybe_headers = headerMap(data);

    if (!maybe_headers) {
      return Matcher::DataInputGetResult::NoData(Matcher::DataAvailability::NotAvailable);
    }

    auto header_string = HeaderUtility::getAllOfHeaderAsString(*maybe_headers, name_, ",");

    if (!header_string.backingString().empty()) {
      return Matcher::DataInputGetResult::CreateString(
          std::move(header_string).releaseBackingString());
    }
    if (header_string.result()) {
      // A single value is a view into the header map, which outlives the match.
      return Matcher::DataInputGetResult::CreateStringView(*header_string.result());
    }

    return Matcher::DataInputGetResult::NoData();
  }

private:
  const LowerCaseString name_;
};

/**
 * Common base class for all the header/trailer DataInputsFactory.
 */
template <class DataInputType, class ProtoType>
class HttpHeadersDataInputFactoryBase : public Matcher::DataInputFactory<HttpMatchingData> {
public:
  explicit HttpHeadersDataInputFactoryBase(const std::string& name) : name_(name) {}

  std::string name() const override { return "envoy.matching.inputs." + name_; }

  Matcher::DataInputFactoryCb<HttpMatchingData>
  createDataInputFactoryCb(const Protobuf::Message& config,
                           ProtobufMessage::ValidationVisitor& validation_visitor) override {
    const auto& typed_config =
        MessageUtil::downcastAndValidate<const ProtoType&>(config, validation_visitor);

    return [header_name = typed_config.header_name()] {
      return std::make_unique<DataInputType>(header_name);
    };
  };
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<ProtoType>();
  }

private:
  const std::string name_;
};

class HttpRequestHeadersDataInput : public HttpHeadersDataInputBase<RequestHeaderMap> {
public:
  explicit HttpRequestHeadersDataInput(const std::string& name) : HttpHeadersDataInputBase(name) {}

  OptRef<const RequestHeaderMap> headerMap(const HttpMatchingData& data) const override {
    return data.requestHeaders();
  }
};

class HttpRequestHeadersDataInputFactory
    : public HttpHeadersDataInputFactoryBase<
          HttpRequestHeadersDataInput, envoy::type::matcher::v3::HttpRequestHeaderMatchInput> {
public:
  HttpRequestHeadersDataInputFactory() : HttpHeadersDataInputFactoryBase("request_headers") {}
};

DECLARE_FACTORY(HttpRequestHeadersDataInputFactory);

class HttpResponseHeadersDataInput : public HttpHeadersDataInputBase<ResponseHeaderMap> {
public:
  explicit HttpResponseHeadersDataInput(const std::string& name) : HttpHeadersDataInputBase(name) {}

  OptRef<const ResponseHeaderMap> headerMap(const HttpMatchingData& data) const override {
    return data.responseHeaders();
  }
};

class HttpResponseHeadersDataInputFactory
    : public HttpHeadersDataInputFactoryBase<
          HttpResponseHeadersDataInput, envoy::type::matcher::v3::HttpResponseHeaderMatchInput> {
public:
  HttpResponseHeadersDataInputFactory() : HttpHeadersDataInputFactoryBase("response_headers") {}
};

DECLARE_FACTORY(HttpResponseHeadersDataInputFactory);

class HttpRequestTrailersDataInput : public HttpHeadersDataInputBase<RequestTrailerMap> {
public:
  explicit HttpRequestTrailersDataInput(const std::string& name) : HttpHeadersDataInputBase(name) {}

  OptRef<const RequestTrailerMap> headerMap(const HttpMatchingData& data) const override {
    return data.requestTrailers();
  }
};

class HttpRequestTrailersDataInputFactory
    : public HttpHeadersDataInputFactoryBase<
          HttpRequestTrailersDataInput, envoy::type::matcher::v3::HttpRequestTrailerMatchInput> {
public:
  HttpRequestTrailersDataInputFactory() : HttpHeadersDataInputFactoryBase("request_trailers") {}
};

DECLARE_FACTORY(HttpRequestTrailersDataInputFactory);

class HttpResponseTrailersDataInput : public HttpHeadersDataInputBase<ResponseTrailerMap> {
public:
  explicit HttpResponseTrailersDataInput(const std::string& name)
      : HttpHeadersDataInputBase(name) {}

  OptRef<const ResponseTrailerMap> headerMap(const HttpMatchingData& data) const override {
    return data.responseTrailers();
  }
};

class HttpResponseTrailersDataInputFactory
    : public HttpHeadersDataInputFactoryBase<
          HttpResponseTrailersDataInput, envoy::type::matcher::v3::HttpResponseTrailerMatchInput> {
public:
  HttpResponseTrailersDataInputFactory() : HttpHeadersDataInputFactoryBase("response_trailers") {}
};

DECLARE_FACTORY(HttpResponseTrailersDataInputFactory);

class HttpRequestQueryParamsDataInput : public Matcher::DataInput<HttpMatchingData> {
public:
  explicit HttpRequestQueryParamsDataInput(const std::string& query_param)
      : query_param_(query_param) {}

  Matcher::DataInputGetResult get(const HttpMatchingData& data) const override {
    const auto maybe_headers = data.requestHeaders();

    if (!maybe_headers) {
      return Matcher::DataInputGetResult::NoData(Matcher::DataAvailability::NotAvailable);
    }

    const auto ret = maybe_headers->Path();
    if (!ret) {
      return Matcher::DataInputGetResult::NoData();
    }

    const absl::string_view path = ret->value().getStringView();
    // Strip URL fragment before locating the query string so a '?' inside a fragment is ignored
    // and the last query parameter value does not include a trailing '#fragment'.
    const absl::string_view path_without_fragment = path.substr(0, path.find('#'));
    const size_t query_start = path_without_fragment.find('?');
    if (query_start == absl::string_view::npos) {
      return Matcher::DataInputGetResult::NoData();
    }

    const absl::string_view query = path_without_fragment.substr(query_start + 1);
    size_t start = 0;
    while (start < query.size()) {
      size_t end = query.find('&', start);
      if (end == absl::string_view::npos) {
        end = query.size();
      }
      const absl::string_view param = query.substr(start, end - start);
      const size_t equal = param.find('=');
      const absl::string_view raw_name =
          equal != absl::string_view::npos ? param.substr(0, equal) : param;

      const bool name_matches = raw_name.find('%') == absl::string_view::npos
                                    ? raw_name == query_param_
                                    : Utility::PercentEncoding::decode(raw_name) == query_param_;
      if (name_matches) {
        if (equal == absl::string_view::npos) {
          return Matcher::DataInputGetResult::CreateStringView("");
        }
        const absl::string_view raw_value = param.substr(equal + 1);
        if (raw_value.find('%') == absl::string_view::npos) {
          // View into the request header map, which outlives the match evaluation.
          return Matcher::DataInputGetResult::CreateStringView(raw_value);
        }
        return Matcher::DataInputGetResult::CreateString(
            Utility::PercentEncoding::decode(raw_value));
      }

      start = end + 1;
    }

    return Matcher::DataInputGetResult::NoData();
  }

private:
  const std::string query_param_;
};

class HttpRequestQueryParamsDataInputFactory : public Matcher::DataInputFactory<HttpMatchingData> {
public:
  std::string name() const override { return "query_params"; }

  Matcher::DataInputFactoryCb<HttpMatchingData>
  createDataInputFactoryCb(const Protobuf::Message& config,
                           ProtobufMessage::ValidationVisitor& validation_visitor) override {
    const auto& typed_config = MessageUtil::downcastAndValidate<
        const envoy::type::matcher::v3::HttpRequestQueryParamMatchInput&>(config,
                                                                          validation_visitor);

    return [query_param = typed_config.query_param()] {
      return std::make_unique<HttpRequestQueryParamsDataInput>(query_param);
    };
  };
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<envoy::type::matcher::v3::HttpRequestQueryParamMatchInput>();
  }
};

DECLARE_FACTORY(HttpRequestQueryParamsDataInputFactory);

class HttpRequestPathDataInput : public Matcher::DataInput<HttpMatchingData> {
public:
  HttpRequestPathDataInput(bool ignore_case, bool ensure_trailing_slash)
      : ignore_case_(ignore_case), ensure_trailing_slash_(ensure_trailing_slash) {}

  Matcher::DataInputGetResult get(const HttpMatchingData& data) const override {
    const auto maybe_headers = data.requestHeaders();
    if (!maybe_headers) {
      return Matcher::DataInputGetResult::NoData(Matcher::DataAvailability::NotAvailable);
    }

    const auto path_entry = maybe_headers->Path();
    if (path_entry == nullptr) {
      return Matcher::DataInputGetResult::NoData();
    }

    const absl::string_view clean_path =
        PathUtil::removeQueryAndFragment(path_entry->value().getStringView());
    const bool needs_trailing_slash =
        ensure_trailing_slash_ && !clean_path.empty() && !absl::EndsWith(clean_path, "/");
    const bool needs_lowercase =
        ignore_case_ && std::any_of(clean_path.begin(), clean_path.end(), [](char c) {
          return absl::ascii_isupper(static_cast<unsigned char>(c));
        });
    if (!needs_lowercase && !needs_trailing_slash) {
      // View into the request header map, which outlives the match evaluation.
      return Matcher::DataInputGetResult::CreateStringView(clean_path);
    }

    std::string result;
    result.reserve(clean_path.size() + (needs_trailing_slash ? 1 : 0));
    if (needs_lowercase) {
      for (const char c : clean_path) {
        result.push_back(absl::ascii_tolower(static_cast<unsigned char>(c)));
      }
    } else {
      result.append(clean_path.data(), clean_path.size());
    }
    if (needs_trailing_slash) {
      result.push_back('/');
    }
    return Matcher::DataInputGetResult::CreateString(std::move(result));
  }

private:
  const bool ignore_case_;
  const bool ensure_trailing_slash_;
};

class HttpRequestPathDataInputFactory : public Matcher::DataInputFactory<HttpMatchingData> {
public:
  std::string name() const override { return "envoy.matching.inputs.request_path"; }

  Matcher::DataInputFactoryCb<HttpMatchingData>
  createDataInputFactoryCb(const Protobuf::Message& config,
                           ProtobufMessage::ValidationVisitor& validation_visitor) override {
    const auto& typed_config = MessageUtil::downcastAndValidate<
        const envoy::type::matcher::v3::HttpRequestPathMatchInput&>(config, validation_visitor);

    return [ignore_case = typed_config.ignore_case(),
            ensure_trailing_slash = typed_config.ensure_trailing_slash()] {
      return std::make_unique<HttpRequestPathDataInput>(ignore_case, ensure_trailing_slash);
    };
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<envoy::type::matcher::v3::HttpRequestPathMatchInput>();
  }
};

DECLARE_FACTORY(HttpRequestPathDataInputFactory);

} // namespace Matching
} // namespace Http
} // namespace Envoy
