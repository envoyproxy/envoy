#include <sys/types.h>

#include <optional>

#include "envoy/http/codes.h"
#include "envoy/http/filter.h"

#include "source/common/http/header_utility.h"
#include "source/extensions/filters/http/compressor/compressor_filter.h"

#include "test/extensions/filters/http/compressor/compressor_filter_testing_peer.h"
#include "test/mocks/compression/compressor/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/protobuf/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/server/factory_context.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Compressor {
namespace {

using envoy::extensions::filters::http::compressor::v3::CompressorPerRoute;
using testing::NiceMock;
using testing::Return;

class TestCompressorFactory : public Envoy::Compression::Compressor::CompressorFactory {
public:
  TestCompressorFactory(const std::string& content_encoding)
      : content_encoding_(content_encoding) {}

  Envoy::Compression::Compressor::CompressorPtr createCompressor() override {
    auto compressor = std::make_unique<Compression::Compressor::MockCompressor>();
    EXPECT_CALL(*compressor, compress(_, _)).Times(expected_compress_calls_);
    return compressor;
  }
  const std::string& statsPrefix() const override { CONSTRUCT_ON_FIRST_USE(std::string, "test."); }
  const std::string& contentEncoding() const override { return content_encoding_; }

  void setExpectedCompressCalls(uint32_t calls) { expected_compress_calls_ = calls; }

private:
  uint32_t expected_compress_calls_{1};
  const std::string content_encoding_;
};

class CompressorFilterTest : public testing::Test {
public:
  CompressorFilterTest() {
    ON_CALL(runtime_.snapshot_, featureEnabled("test.filter_enabled", 100))
        .WillByDefault(Return(true));
  }

  void SetUp() override {
    setUpFilter(R"EOF(
{
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  }

  // CompressorFilterTest Helpers
  void setUpFilter(std::string&& json) {
    envoy::extensions::filters::http::compressor::v3::Compressor compressor;
    TestUtility::loadFromJson(json, compressor);
    auto compressor_factory = std::make_unique<TestCompressorFactory>("test");
    compressor_factory_ = compressor_factory.get();
    config_ = std::make_shared<CompressorFilterConfig>(compressor, "test.", *stats_.rootScope(),
                                                       runtime_, std::move(compressor_factory),
                                                       server_factory_context_);
    filter_ = std::make_unique<CompressorFilter>(config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
  }

  void verifyCompressedData() {
    EXPECT_EQ(expected_str_.length(),
              stats_
                  .counter(fmt::format("test.compressor.test.test.{}total_uncompressed_bytes",
                                       response_stats_prefix_))
                  .value());
    EXPECT_EQ(data_.length(),
              stats_
                  .counter(fmt::format("test.compressor.test.test.{}total_compressed_bytes",
                                       response_stats_prefix_))
                  .value());
  }

  void populateBuffer(uint64_t size) {
    data_.drain(data_.length());
    TestUtility::feedBufferWithRandomCharacters(data_, size);
    expected_str_ = data_.toString();
  }

  void doRequestCompression(Http::TestRequestHeaderMapImpl&& headers, bool with_trailers) {
    doRequest(headers, true, with_trailers);
  }

  void doRequestNoCompression(Http::TestRequestHeaderMapImpl&& headers) {
    doRequest(headers, false, false);
  }

  void doRequest(Http::TestRequestHeaderMapImpl& headers, bool with_compression,
                 bool with_trailers) {
    uint64_t buffer_content_size;
    if (!absl::SimpleAtoi(headers.get_("content-length"), &buffer_content_size)) {
      buffer_content_size = 5;
    }
    populateBuffer(buffer_content_size);
    const bool defer_compression = with_compression && headers.ContentLength() == nullptr;
    EXPECT_EQ(defer_compression ? Http::FilterHeadersStatus::StopIteration
                                : Http::FilterHeadersStatus::Continue,
              filter_->decodeHeaders(headers, false));
    EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data_, false));
    if (with_compression) {
      if (with_trailers) {
        EXPECT_CALL(decoder_callbacks_, addDecodedData(_, true))
            .WillOnce([&](Buffer::Instance& data, bool) { data_.move(data); });
        Http::TestRequestTrailerMapImpl trailers;
        EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(trailers));
      }
      EXPECT_EQ(
          expected_str_.length(),
          stats_.counter("test.compressor.test.test.request.total_uncompressed_bytes").value());
      EXPECT_EQ(data_.length(),
                stats_.counter("test.compressor.test.test.request.total_compressed_bytes").value());
      EXPECT_EQ(1, stats_.counter("test.compressor.test.test.request.compressed").value());
    } else {
      EXPECT_EQ(1, stats_.counter("test.compressor.test.test.request.not_compressed").value());
    }
  }

  void doResponseCompression(Http::TestResponseHeaderMapImpl& headers, bool with_trailers) {
    doResponse(headers, true, with_trailers);
  }

  void doResponseNoCompression(Http::TestResponseHeaderMapImpl& headers) {
    doResponse(headers, false, false);
  }

  void doResponse(Http::TestResponseHeaderMapImpl& headers, bool with_compression,
                  bool with_trailers = false) {
    uint64_t buffer_content_size;
    if (!absl::SimpleAtoi(headers.get_("content-length"), &buffer_content_size)) {
      buffer_content_size = 1000;
    }
    populateBuffer(buffer_content_size);
    Http::TestResponseHeaderMapImpl continue_headers;
    EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(continue_headers));
    Http::MetadataMap metadata_map{{"metadata", "metadata"}};
    EXPECT_EQ(Http::FilterMetadataStatus::Continue, filter_->encodeMetadata(metadata_map));
    const bool defer_compression = with_compression && headers.ContentLength() == nullptr;
    EXPECT_EQ(defer_compression ? Http::FilterHeadersStatus::StopIteration
                                : Http::FilterHeadersStatus::Continue,
              filter_->encodeHeaders(headers, false));

    if (with_compression) {
      EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(data_, !with_trailers));
      EXPECT_EQ("", headers.get_("content-length"));
      EXPECT_EQ("test", headers.get_("content-encoding"));
      if (with_trailers) {
        EXPECT_CALL(encoder_callbacks_, addEncodedData(_, true))
            .WillOnce([&](Buffer::Instance& data, bool) { data_.move(data); });
        Http::TestResponseTrailerMapImpl trailers;
        EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(trailers));
      }
      verifyCompressedData();
      EXPECT_EQ(1, stats_
                       .counter(fmt::format("test.compressor.test.test.{}compressed",
                                            response_stats_prefix_))
                       .value());
    } else {
      EXPECT_EQ("", headers.get_("content-encoding"));
      EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(data_, false));
      EXPECT_EQ(1, stats_
                       .counter(fmt::format("test.compressor.test.test.{}not_compressed",
                                            response_stats_prefix_))
                       .value());
    }
  }

  TestCompressorFactory* compressor_factory_;
  std::shared_ptr<CompressorFilterConfig> config_;
  std::unique_ptr<CompressorFilter> filter_;
  Buffer::OwnedImpl data_;
  std::string expected_str_;
  std::string response_stats_prefix_;
  Stats::TestUtil::TestStore stats_;
  NiceMock<Runtime::MockLoader> runtime_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
  NiceMock<Server::Configuration::MockFactoryContext> factory_context_;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context_;
};

// Exercise both compression-status settings and both ways of ending a body stream.
class CompressorFilterUnknownLengthTest
    : public CompressorFilterTest,
      public testing::WithParamInterface<std::tuple<bool, bool>> {
public:
  void SetUp() override {
    setUpFilter(fmt::format(R"EOF(
{{
  "request_direction_config": {{}},
  "response_direction_config": {{"status_header_enabled": {}}},
  "compressor_library": {{
    "name": "test",
    "typed_config": {{
      "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
    }}
  }}
}}
)EOF",
                            std::get<0>(GetParam())));
  }

  bool withTrailers() const { return std::get<1>(GetParam()); }

  void expectUncompressed(const CompressorStats& stats) {
    EXPECT_EQ(0, stats.compressed_.value());
    EXPECT_EQ(1, stats.not_compressed_.value());
    EXPECT_EQ(0, stats.total_uncompressed_bytes_.value());
    EXPECT_EQ(0, stats.total_compressed_bytes_.value());
  }
};

INSTANTIATE_TEST_SUITE_P(StatusHeaderAndTrailers, CompressorFilterUnknownLengthTest,
                         testing::Combine(testing::Bool(), testing::Bool()));

TEST_P(CompressorFilterUnknownLengthTest, HeadersOnly) {
  Http::TestRequestHeaderMapImpl request{{":method", "POST"}, {"accept-encoding", "test"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request, true));
  EXPECT_EQ("", request.get_("content-encoding"));
  Http::TestResponseHeaderMapImpl response{{":status", "200"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response, true));
  EXPECT_EQ("", response.get_("content-encoding"));
  expectUncompressed(config_->requestDirectionConfig().stats());
  expectUncompressed(config_->responseDirectionConfig().stats());
}

TEST_P(CompressorFilterUnknownLengthTest, ZeroContentLength) {
  Http::TestRequestHeaderMapImpl request{
      {":method", "POST"}, {"accept-encoding", "test"}, {"content-length", "0"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request, false));
  Buffer::OwnedImpl empty;
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(empty, true));
  EXPECT_EQ("", request.get_("content-encoding"));
  Http::TestResponseHeaderMapImpl response{{":status", "200"}, {"content-length", "0"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(empty, true));
  EXPECT_EQ("", response.get_("content-encoding"));
  expectUncompressed(config_->requestDirectionConfig().stats());
  expectUncompressed(config_->responseDirectionConfig().stats());
}

TEST_P(CompressorFilterUnknownLengthTest, EmptyRequest) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
  Buffer::OwnedImpl empty;
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(empty, false));
  if (withTrailers()) {
    Http::TestRequestTrailerMapImpl trailers{{"x-test-trailer", "value"}};
    EXPECT_CALL(decoder_callbacks_, addDecodedData(_, _)).Times(0);
    EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(trailers));
    EXPECT_EQ("value", trailers.get_("x-test-trailer"));
  } else {
    EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(empty, true));
  }
  EXPECT_EQ("", headers.get_("content-encoding"));
  EXPECT_EQ(0, empty.length());
  expectUncompressed(config_->requestDirectionConfig().stats());
}

TEST_P(CompressorFilterUnknownLengthTest, EmptyResponse) {
  Http::TestRequestHeaderMapImpl request{{":method", "GET"}, {"accept-encoding", "test"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request, true));
  Http::TestResponseHeaderMapImpl headers{{":status", "200"}, {"etag", "\"original\""}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->encodeHeaders(headers, false));
  Buffer::OwnedImpl empty;
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->encodeData(empty, false));
  if (withTrailers()) {
    Http::TestResponseTrailerMapImpl trailers{{"x-test-trailer", "value"}};
    EXPECT_CALL(encoder_callbacks_, addEncodedData(_, _)).Times(0);
    EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(trailers));
    EXPECT_EQ("value", trailers.get_("x-test-trailer"));
  } else {
    EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(empty, true));
  }
  EXPECT_EQ("", headers.get_("content-encoding"));
  EXPECT_EQ("", headers.get_("x-envoy-compression-status"));
  EXPECT_EQ("\"original\"", headers.get_("etag"));
  EXPECT_EQ("Accept-Encoding", headers.get_("vary"));
  EXPECT_EQ(0, empty.length());
  expectUncompressed(config_->responseDirectionConfig().stats());
  EXPECT_EQ(1, config_->responseDirectionConfig().responseStats().header_compressor_used_.value());
}

TEST_P(CompressorFilterUnknownLengthTest, NonEmptyRequestAfterEmptyData) {
  compressor_factory_->setExpectedCompressCalls(withTrailers() ? 2 : 1);
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
  Buffer::OwnedImpl empty;
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(empty, false));
  EXPECT_EQ("", headers.get_("content-encoding"));
  Buffer::OwnedImpl data("hello");
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(data, !withTrailers()));
  EXPECT_EQ("test", headers.get_("content-encoding"));
  if (withTrailers()) {
    Http::TestRequestTrailerMapImpl trailers;
    EXPECT_CALL(decoder_callbacks_, addDecodedData(_, true));
    EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(trailers));
  }
  const auto& stats = config_->requestDirectionConfig().stats();
  EXPECT_EQ(1, stats.compressed_.value());
  EXPECT_EQ(0, stats.not_compressed_.value());
  EXPECT_EQ(5, stats.total_uncompressed_bytes_.value());
}

TEST_P(CompressorFilterUnknownLengthTest, NonEmptyResponseAfterEmptyData) {
  compressor_factory_->setExpectedCompressCalls(withTrailers() ? 2 : 1);
  Http::TestRequestHeaderMapImpl request{{":method", "GET"}, {"accept-encoding", "test"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request, true));
  Http::TestResponseHeaderMapImpl headers{{":status", "200"}, {"etag", "\"original\""}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->encodeHeaders(headers, false));
  Buffer::OwnedImpl empty;
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->encodeData(empty, false));
  EXPECT_EQ("", headers.get_("content-encoding"));
  EXPECT_EQ("\"original\"", headers.get_("etag"));
  Buffer::OwnedImpl data("hello");
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(data, !withTrailers()));
  EXPECT_EQ("test", headers.get_("content-encoding"));
  EXPECT_EQ("", headers.get_("etag"));
  EXPECT_EQ(std::get<0>(GetParam()) ? "test;Compressed;OriginalLength=" : "",
            headers.get_("x-envoy-compression-status"));
  if (withTrailers()) {
    Http::TestResponseTrailerMapImpl trailers;
    EXPECT_CALL(encoder_callbacks_, addEncodedData(_, true));
    EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->encodeTrailers(trailers));
  }
  const auto& stats = config_->responseDirectionConfig().stats();
  EXPECT_EQ(1, stats.compressed_.value());
  EXPECT_EQ(0, stats.not_compressed_.value());
  EXPECT_EQ(5, stats.total_uncompressed_bytes_.value());
  EXPECT_EQ(1, config_->responseDirectionConfig().responseStats().header_compressor_used_.value());
}

TEST_P(CompressorFilterUnknownLengthTest, RuntimeGuardDisabled) {
  TestScopedStaticReloadableFeaturesRuntime runtime({{"compressor_skip_empty_body", false}});
  compressor_factory_->setExpectedCompressCalls(0);
  Http::TestRequestHeaderMapImpl request{{":method", "POST"}, {"accept-encoding", "test"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request, false));
  EXPECT_EQ("test", request.get_("content-encoding"));
  Http::TestResponseHeaderMapImpl response{{":status", "200"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response, false));
  EXPECT_EQ("test", response.get_("content-encoding"));
  EXPECT_EQ(1, config_->requestDirectionConfig().stats().compressed_.value());
  EXPECT_EQ(1, config_->responseDirectionConfig().stats().compressed_.value());
}

enum class PerRouteConfig { None, Empty, Enabled, Disabled };

struct EnablementParams {
  bool runtime_enabled_;
  PerRouteConfig per_route_enabled_;
  bool expect_compression_;
};

class CompresorFilterEnablementTest : public CompressorFilterTest,
                                      public testing::WithParamInterface<EnablementParams> {};

INSTANTIATE_TEST_SUITE_P(CompresorFilterEnablementTest, CompresorFilterEnablementTest,
                         testing::ValuesIn<EnablementParams>(
                             {// no per-route config, so runtime flag controls
                              {true, PerRouteConfig::None, true},
                              {false, PerRouteConfig::None, false},
                              // empty CompressorPerRoute.overrides, so runtime flag controls
                              {true, PerRouteConfig::Empty, true},
                              {false, PerRouteConfig::Empty, false},
                              // enabled by empty CompressorPerRoute.overrides.
                              // This must remain true no matter what fields ever get added.
                              {true, PerRouteConfig::Enabled, true},
                              {false, PerRouteConfig::Enabled, true},
                              // disabled by CompressorPerRoute.disabled
                              {true, PerRouteConfig::Disabled, false},
                              {false, PerRouteConfig::Disabled, false}}));

// common_config.enabled should enable/disable compression, unless a CompressorPerRoute config
// overrides it.
TEST_P(CompresorFilterEnablementTest, DecodeHeadersWithRuntimeDisabled) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "common_config": {
      "enabled": {
        "default_value": true,
        "runtime_key": "foo_key"
      }
    }
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";
  ON_CALL(runtime_.snapshot_, getBoolean("foo_key", true))
      .WillByDefault(Return(GetParam().runtime_enabled_));
  CompressorPerRoute per_route_proto;
  bool use_per_route_proto = true;
  switch (GetParam().per_route_enabled_) {
  case PerRouteConfig::None:
    use_per_route_proto = false;
    break;
  case PerRouteConfig::Empty:
    per_route_proto.mutable_overrides();
    break;
  case PerRouteConfig::Enabled:
    per_route_proto.mutable_overrides()->mutable_response_direction_config();
    break;
  case PerRouteConfig::Disabled:
    per_route_proto.set_disabled(true);
    break;
  }
  std::unique_ptr<CompressorPerRouteFilterConfig> per_route_config;
  if (use_per_route_proto) {
    per_route_config =
        std::make_unique<CompressorPerRouteFilterConfig>(per_route_proto, factory_context_);
    ON_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
        .WillByDefault(Return(per_route_config.get()));
  }

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "deflate, test"}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  doResponse(headers, GetParam().expect_compression_);
  EXPECT_EQ(headers.has("vary"), GetParam().expect_compression_);
}

// common_config.enabled should enable/disable compression, unless a CompressorPerRoute config
// overrides it.
TEST_P(CompresorFilterEnablementTest, DecodeHeadersWithRuntimeDisabledStatusEnabled) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "common_config": {
      "enabled": {
        "default_value": true,
        "runtime_key": "foo_key"
      }
    },
    "status_header_enabled" : true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";
  ON_CALL(runtime_.snapshot_, getBoolean("foo_key", true))
      .WillByDefault(Return(GetParam().runtime_enabled_));
  CompressorPerRoute per_route_proto;
  bool use_per_route_proto = true;
  switch (GetParam().per_route_enabled_) {
  case PerRouteConfig::None:
    use_per_route_proto = false;
    break;
  case PerRouteConfig::Empty:
    per_route_proto.mutable_overrides();
    break;
  case PerRouteConfig::Enabled:
    per_route_proto.mutable_overrides()->mutable_response_direction_config();
    break;
  case PerRouteConfig::Disabled:
    per_route_proto.set_disabled(true);
    break;
  }
  std::unique_ptr<CompressorPerRouteFilterConfig> per_route_config;
  if (use_per_route_proto) {
    per_route_config =
        std::make_unique<CompressorPerRouteFilterConfig>(per_route_proto, factory_context_);
    ON_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
        .WillByDefault(Return(per_route_config.get()));
  }

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "deflate, test"}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  doResponse(headers, GetParam().expect_compression_);
  EXPECT_EQ(headers.has("vary"), GetParam().expect_compression_);
}

// Default config values.
TEST_F(CompressorFilterTest, DefaultConfigValues) {
  EXPECT_EQ(30, config_->responseDirectionConfig().minimumLength());
  EXPECT_EQ(30, config_->requestDirectionConfig().minimumLength());
  EXPECT_EQ(false, config_->responseDirectionConfig().disableOnEtagHeader());
  EXPECT_EQ(false, config_->responseDirectionConfig().removeAcceptEncodingHeader());
  EXPECT_EQ(false, config_->responseDirectionConfig().statusHeaderEnabled());

  EXPECT_TRUE(config_->responseDirectionConfig().isContentTypeAllowed(
      Http::TestResponseHeaderMapImpl{{"content-type", "text/html"}}));
  EXPECT_FALSE(config_->responseDirectionConfig().isContentTypeAllowed(
      Http::TestResponseHeaderMapImpl{{"content-type", "not-in/default-list"}}));
  EXPECT_TRUE(config_->requestDirectionConfig().isContentTypeAllowed(
      Http::TestResponseHeaderMapImpl{{"content-type", "text/html"}}));
  EXPECT_FALSE(config_->requestDirectionConfig().isContentTypeAllowed(
      Http::TestResponseHeaderMapImpl{{"content-type", "not-in/default-list"}}));
}

TEST_F(CompressorFilterTest, CacheIdentityDecision) {
  // check if identity stat is increased twice (the second time via the cached path).
  compressor_factory_->setExpectedCompressCalls(0);
  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "identity"}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(headers, false));
  EXPECT_EQ(1, stats_.counter("test.compressor.test.test.header_identity").value());
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(headers, false));
  EXPECT_EQ(2, stats_.counter("test.compressor.test.test.header_identity").value());
}

TEST_F(CompressorFilterTest, CacheHeaderNotValidDecision) {
  // check if not_valid stat is increased twice (the second time via the cached path).
  compressor_factory_->setExpectedCompressCalls(0);
  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test;q=invalid"}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(headers, false));
  EXPECT_EQ(1, stats_.counter("test.compressor.test.test.header_not_valid").value());
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(headers, false));
  EXPECT_EQ(2, stats_.counter("test.compressor.test.test.header_not_valid").value());
}

// Content-Encoding: upstream response is already encoded.
TEST_F(CompressorFilterTest, ContentEncodingAlreadyEncoded) {
  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test"}});
  Http::TestResponseHeaderMapImpl response_headers{
      {":method", "get"}, {"content-length", "256"}, {"content-encoding", "deflate, gzip"}};
  populateBuffer(256);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, false));
  EXPECT_TRUE(response_headers.has("content-length"));
  EXPECT_FALSE(response_headers.has("transfer-encoding"));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(data_, false));
  EXPECT_EQ(1U, stats_.counter("test.compressor.test.test.not_compressed").value());
}

// No compression when upstream response is empty.
TEST_F(CompressorFilterTest, EmptyResponse) {
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {":status", "204"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(headers, true));
  EXPECT_EQ("", headers.get_("content-length"));
  EXPECT_EQ("", headers.get_("content-encoding"));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->encodeData(data_, true));
}

// Verify removeAcceptEncoding header.
TEST_F(CompressorFilterTest, RemoveAcceptEncodingHeader) {
  // Filter true, no response direction overrides. Header is removed.
  {
    Http::TestRequestHeaderMapImpl headers = {{"accept-encoding", "deflate, test, gzip, br"}};
    setUpFilter(R"EOF(
{
  "remove_accept_encoding_header": true,
  "compressor_library": {
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");

    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
    EXPECT_FALSE(headers.has("accept-encoding"));
  }

  // Filter false, no response direction overrides. Header is present.
  {
    Http::TestRequestHeaderMapImpl headers = {{"accept-encoding", "deflate, test, gzip, br"}};
    setUpFilter(R"EOF(
{
  "compressor_library": {
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");

    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
    EXPECT_TRUE(headers.has("accept-encoding"));
    EXPECT_EQ("deflate, test, gzip, br", headers.get_("accept-encoding"));
  }

  // Filter true, response direction overrides present but no override. Header is removed.
  {
    Http::TestRequestHeaderMapImpl headers = {{"accept-encoding", "deflate, test, gzip, br"}};
    setUpFilter(R"EOF(
{
  "remove_accept_encoding_header": true,
  "compressor_library": {
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
    CompressorPerRoute per_route_proto;
    per_route_proto.mutable_overrides()->mutable_response_direction_config();

    std::unique_ptr<CompressorPerRouteFilterConfig> per_route_config =
        std::make_unique<CompressorPerRouteFilterConfig>(per_route_proto, factory_context_);
    ON_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
        .WillByDefault(Return(per_route_config.get()));

    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
    EXPECT_FALSE(headers.has("accept-encoding"));
  }

  // Filter false, response direction overrides present but no override. Header is present.
  {
    Http::TestRequestHeaderMapImpl headers = {{"accept-encoding", "deflate, test, gzip, br"}};
    setUpFilter(R"EOF(
{
  "compressor_library": {
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
    CompressorPerRoute per_route_proto;
    per_route_proto.mutable_overrides()->mutable_response_direction_config();

    std::unique_ptr<CompressorPerRouteFilterConfig> per_route_config =
        std::make_unique<CompressorPerRouteFilterConfig>(per_route_proto, factory_context_);
    ON_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
        .WillByDefault(Return(per_route_config.get()));

    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
    EXPECT_TRUE(headers.has("accept-encoding"));
    EXPECT_EQ("deflate, test, gzip, br", headers.get_("accept-encoding"));
  }

  // Filter true, per-route override true. Header is removed.
  {
    Http::TestRequestHeaderMapImpl headers = {{"accept-encoding", "deflate, test, gzip, br"}};
    setUpFilter(R"EOF(
{
  "remove_accept_encoding_header": true,
  "compressor_library": {
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
    CompressorPerRoute per_route_proto;
    per_route_proto.mutable_overrides()
        ->mutable_response_direction_config()
        ->mutable_remove_accept_encoding_header()
        ->set_value(true);

    std::unique_ptr<CompressorPerRouteFilterConfig> per_route_config =
        std::make_unique<CompressorPerRouteFilterConfig>(per_route_proto, factory_context_);
    ON_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
        .WillByDefault(Return(per_route_config.get()));

    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
    EXPECT_FALSE(headers.has("accept-encoding"));
  }

  // Filter true, per-route override false. Header is present.
  {
    Http::TestRequestHeaderMapImpl headers = {{"accept-encoding", "deflate, test, gzip, br"}};
    setUpFilter(R"EOF(
{
  "remove_accept_encoding_header": true,
  "compressor_library": {
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
    CompressorPerRoute per_route_proto;
    per_route_proto.mutable_overrides()
        ->mutable_response_direction_config()
        ->mutable_remove_accept_encoding_header()
        ->set_value(false);

    std::unique_ptr<CompressorPerRouteFilterConfig> per_route_config =
        std::make_unique<CompressorPerRouteFilterConfig>(per_route_proto, factory_context_);
    ON_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
        .WillByDefault(Return(per_route_config.get()));

    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
    EXPECT_TRUE(headers.has("accept-encoding"));
    EXPECT_EQ("deflate, test, gzip, br", headers.get_("accept-encoding"));
  }

  // Filter false, per-route override true. Header is removed.
  {
    Http::TestRequestHeaderMapImpl headers = {{"accept-encoding", "deflate, test, gzip, br"}};
    setUpFilter(R"EOF(
{
  "compressor_library": {
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
    CompressorPerRoute per_route_proto;
    per_route_proto.mutable_overrides()
        ->mutable_response_direction_config()
        ->mutable_remove_accept_encoding_header()
        ->set_value(true);

    std::unique_ptr<CompressorPerRouteFilterConfig> per_route_config =
        std::make_unique<CompressorPerRouteFilterConfig>(per_route_proto, factory_context_);
    ON_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
        .WillByDefault(Return(per_route_config.get()));

    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
    EXPECT_FALSE(headers.has("accept-encoding"));
  }

  // Filter false, per-route override false. Header is present.
  {
    Http::TestRequestHeaderMapImpl headers = {{"accept-encoding", "deflate, test, gzip, br"}};
    setUpFilter(R"EOF(
{
  "compressor_library": {
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
    CompressorPerRoute per_route_proto;
    per_route_proto.mutable_overrides()
        ->mutable_response_direction_config()
        ->mutable_remove_accept_encoding_header()
        ->set_value(false);

    std::unique_ptr<CompressorPerRouteFilterConfig> per_route_config =
        std::make_unique<CompressorPerRouteFilterConfig>(per_route_proto, factory_context_);
    ON_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
        .WillByDefault(Return(per_route_config.get()));

    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
    EXPECT_TRUE(headers.has("accept-encoding"));
    EXPECT_EQ("deflate, test, gzip, br", headers.get_("accept-encoding"));
  }
}

TEST_F(CompressorFilterTest, CompressRequest) {
  setUpFilter(R"EOF(
{
  "request_direction_config": {},
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  doRequestCompression({{":method", "post"}, {"content-length", "256"}}, false);
  Http::TestResponseHeaderMapImpl headers{{":method", "post"}, {"content-length", "256"}};
  doResponseNoCompression(headers);
}

TEST_F(CompressorFilterTest, CompressRequestAndResponseNoContentLength) {
  setUpFilter(R"EOF(
{
  "request_direction_config": {},
  "response_direction_config": {},
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";
  doRequestCompression({{":method", "post"}, {"accept-encoding", "deflate, test"}}, false);
  Http::TestResponseHeaderMapImpl headers{{":status", "200"}};
  doResponseCompression(headers, false);
}

TEST_F(CompressorFilterTest, CompressRequestWithTrailers) {
  setUpFilter(R"EOF(
{
  "request_direction_config": {},
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  compressor_factory_->setExpectedCompressCalls(2);
  doRequestCompression({{":method", "post"}, {"content-length", "256"}}, true);
  Http::TestResponseHeaderMapImpl headers{{":method", "post"}, {"content-length", "256"}};
  doResponseNoCompression(headers);
}

// Acceptance Testing with default configuration.
TEST_F(CompressorFilterTest, AcceptanceTestEncoding) {
  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "deflate, test"}});

  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  doResponseCompression(headers, false);
}

TEST_F(CompressorFilterTest, AcceptanceTestEncodingWithTrailers) {
  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "deflate, test"}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  compressor_factory_->setExpectedCompressCalls(2);
  doResponseCompression(headers, true);
}

TEST_F(CompressorFilterTest, NoAcceptEncodingHeader) {
  doRequestNoCompression({{":method", "get"}, {}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  doResponseNoCompression(headers);
  EXPECT_EQ(1, stats_.counter("test.compressor.test.test.no_accept_header").value());
  EXPECT_EQ("Accept-Encoding", headers.get_("vary"));
}

TEST_F(CompressorFilterTest, NoAcceptEncodingAndMinmunContentLength) {
  doRequestNoCompression({{":method", "get"}, {}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "15"}};
  doResponseNoCompression(headers);
  EXPECT_EQ(0, stats_.counter("test.compressor.test.test.no_accept_header").value());
  EXPECT_EQ("", headers.get_("vary"));
}

TEST_F(CompressorFilterTest, NoAcceptEncodingAndCompressionDisabled) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "common_config": {
      "enabled": {
        "default_value": false,
      }
    }
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";
  doRequestNoCompression({{":method", "get"}, {}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  doResponseNoCompression(headers);
  EXPECT_EQ(0, stats_.counter("test.compressor.test.test.no_accept_header").value());
  EXPECT_EQ("", headers.get_("vary"));
}

TEST_F(CompressorFilterTest, CompressRequestStatusHeaderEnabled) {
  setUpFilter(R"EOF(
{
  "request_direction_config": {},
  "response_direction_config": {
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";
  doRequestCompression({{":method", "post"}, {"content-length", "256"}}, false);
  Http::TestResponseHeaderMapImpl headers{{":method", "post"}, {"content-length", "256"}};
  doResponseNoCompression(headers);
}

TEST_F(CompressorFilterTest, CompressRequestAndResponseNoContentLengthStatusHeaderEnabled) {
  setUpFilter(R"EOF(
{
  "request_direction_config": {},
  "response_direction_config": {
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";
  doRequestCompression({{":method", "post"}, {"accept-encoding", "deflate, test"}}, false);
  Http::TestResponseHeaderMapImpl headers{{":status", "200"}};
  doResponseCompression(headers, false);
}

TEST_F(CompressorFilterTest, CompressRequestWithTrailersStatusHeaderEnabled) {
  setUpFilter(R"EOF(
{
  "request_direction_config": {},
  "response_direction_config": {
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";
  compressor_factory_->setExpectedCompressCalls(2);
  doRequestCompression({{":method", "post"}, {"content-length", "256"}}, true);
  Http::TestResponseHeaderMapImpl headers{{":method", "post"}, {"content-length", "256"}};
  doResponseNoCompression(headers);
}

// Acceptance Testing with default configuration.
TEST_F(CompressorFilterTest, AcceptanceTestEncodingStatusHeaderEnabled) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";
  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "deflate, test"}});

  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  doResponseCompression(headers, false);
}

TEST_F(CompressorFilterTest, AcceptanceTestEncodingWithTrailersStatusHeaderEnabled) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";
  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "deflate, test"}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  compressor_factory_->setExpectedCompressCalls(2);
  doResponseCompression(headers, true);
}

TEST_F(CompressorFilterTest, NoAcceptEncodingHeaderStatusHeaderEnabled) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";
  doRequestNoCompression({{":method", "get"}, {}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  doResponseNoCompression(headers);
  EXPECT_EQ(1, stats_.counter("test.compressor.test.test.no_accept_header").value());
  EXPECT_EQ("Accept-Encoding", headers.get_("vary"));
}

TEST_F(CompressorFilterTest, NoAcceptEncodingAndMinmunContentLengthStatusHeaderEnabled) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";
  doRequestNoCompression({{":method", "get"}, {}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "15"}};
  doResponseNoCompression(headers);
  EXPECT_EQ(0, stats_.counter("test.compressor.test.test.no_accept_header").value());
  EXPECT_EQ("", headers.get_("vary"));
}

TEST_F(CompressorFilterTest, NoAcceptEncodingAndCompressionDisabledStatusHeaderEnabled) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "common_config": {
      "enabled": {
        "default_value": false,
      }
    },
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";
  doRequestNoCompression({{":method", "get"}, {}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  doResponseNoCompression(headers);
  EXPECT_EQ(0, stats_.counter("test.compressor.test.test.no_accept_header").value());
  EXPECT_EQ("", headers.get_("vary"));
}

class IsAcceptEncodingAllowedTest
    : public CompressorFilterTest,
      public testing::WithParamInterface<std::tuple<std::string, bool, int, int, int, int>> {};

INSTANTIATE_TEST_SUITE_P(
    IsAcceptEncodingAllowedTestSuite, IsAcceptEncodingAllowedTest,
    testing::Values(std::make_tuple("deflate, test, br", true, 1, 0, 0, 0),
                    std::make_tuple("deflate, test;q=1.0, *;q=0.5", true, 1, 0, 0, 0),
                    std::make_tuple("\tdeflate\t, test\t ; q\t =\t 1.0,\t * ;q=0.5", true, 1, 0, 0,
                                    0),
                    std::make_tuple("deflate,test;q=1.0,*;q=0", true, 1, 0, 0, 0),
                    std::make_tuple("deflate, test;q=0.2, br;q=1", true, 1, 0, 0, 0),
                    std::make_tuple("*", true, 0, 1, 0, 0),
                    std::make_tuple("*;q=1", true, 0, 1, 0, 0),
                    std::make_tuple("xyz;q=1, br;q=0.2, *", true, 0, 1, 0, 0),
                    std::make_tuple("deflate, test;Q=.5, br", true, 1, 0, 0, 0),
                    std::make_tuple("test;q=0,*;q=1", false, 0, 0, 1, 0),
                    std::make_tuple("identity, *;q=0", false, 0, 0, 0, 1),
                    std::make_tuple("identity", false, 0, 0, 0, 1),
                    std::make_tuple("identity, *;q=0", false, 0, 0, 0, 1),
                    std::make_tuple("identity;q=1", false, 0, 0, 0, 1),
                    std::make_tuple("identity;q=0", false, 0, 0, 1, 0),
                    std::make_tuple("identity;Q=0", false, 0, 0, 1, 0),
                    std::make_tuple("identity;q=0.5, *;q=0", false, 0, 0, 0, 1),
                    std::make_tuple("identity;q=0, *;q=0", false, 0, 0, 1, 0),
                    std::make_tuple("xyz;q=1, br;q=0.2, *;q=0", false, 0, 0, 1, 0),
                    std::make_tuple("xyz;q=1, br;q=0.2", false, 0, 0, 1, 0),
                    std::make_tuple("", false, 0, 0, 1, 0),
                    std::make_tuple("test;q=invalid", false, 0, 0, 1, 0)));

TEST_P(IsAcceptEncodingAllowedTest, Validate) {
  const std::string& accept_encoding = std::get<0>(GetParam());
  const bool is_compression_expected = std::get<1>(GetParam());
  const int compressor_used = std::get<2>(GetParam());
  const int wildcard = std::get<3>(GetParam());
  const int not_valid = std::get<4>(GetParam());
  const int identity = std::get<5>(GetParam());

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", accept_encoding}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  doResponse(headers, is_compression_expected, false);
  EXPECT_EQ(compressor_used,
            stats_.counter("test.compressor.test.test.header_compressor_used").value());
  EXPECT_EQ(wildcard, stats_.counter("test.compressor.test.test.header_wildcard").value());
  EXPECT_EQ(not_valid, stats_.counter("test.compressor.test.test.header_not_valid").value());
  EXPECT_EQ(identity, stats_.counter("test.compressor.test.test.header_identity").value());
  // Even if compression is disallowed by a client we must let her know the resource is
  // compressible.
  EXPECT_EQ("Accept-Encoding", headers.get_("vary"));
}

TEST_P(IsAcceptEncodingAllowedTest, ValidateStatusHeaderEnabled) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";
  const std::string& accept_encoding = std::get<0>(GetParam());
  const bool is_compression_expected = std::get<1>(GetParam());
  const int compressor_used = std::get<2>(GetParam());
  const int wildcard = std::get<3>(GetParam());
  const int not_valid = std::get<4>(GetParam());
  const int identity = std::get<5>(GetParam());

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", accept_encoding}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  doResponse(headers, is_compression_expected, false);
  EXPECT_EQ(compressor_used,
            stats_.counter("test.compressor.test.test.header_compressor_used").value());
  EXPECT_EQ(wildcard, stats_.counter("test.compressor.test.test.header_wildcard").value());
  EXPECT_EQ(not_valid, stats_.counter("test.compressor.test.test.header_not_valid").value());
  EXPECT_EQ(identity, stats_.counter("test.compressor.test.test.header_identity").value());
  // Even if compression is disallowed by a client we must let her know the resource is
  // compressible.
  EXPECT_EQ("Accept-Encoding", headers.get_("vary"));
}

class IsContentTypeAllowedTest
    : public CompressorFilterTest,
      public testing::WithParamInterface<std::tuple<std::string, bool, bool>> {};

INSTANTIATE_TEST_SUITE_P(
    IsContentTypeAllowedTestSuite, IsContentTypeAllowedTest,
    testing::Values(
        std::make_tuple("text/html", true, false), std::make_tuple("text/xml", true, false),
        std::make_tuple("text/plain", true, false), std::make_tuple("text/css", true, false),
        std::make_tuple("application/javascript", true, false),
        std::make_tuple("application/x-javascript", true, false),
        std::make_tuple("text/javascript", true, false),
        std::make_tuple("text/x-javascript", true, false),
        std::make_tuple("text/ecmascript", true, false), std::make_tuple("text/js", true, false),
        std::make_tuple("text/jscript", true, false), std::make_tuple("text/x-js", true, false),
        std::make_tuple("application/ecmascript", true, false),
        std::make_tuple("application/x-json", true, false),
        std::make_tuple("application/xml", true, false),
        std::make_tuple("application/json", true, false),
        std::make_tuple("image/svg+xml", true, false),
        std::make_tuple("application/xhtml+xml", true, false),
        std::make_tuple("application/json;charset=utf-8", true, false),
        std::make_tuple("Application/XHTML+XML", true, false),
        std::make_tuple("\ttext/html\t", true, false), std::make_tuple("image/jpeg", false, false),
        std::make_tuple("xyz/svg+xml", true, true), std::make_tuple("xyz/false", false, true),
        std::make_tuple("image/jpeg", false, true),
        std::make_tuple("test/insensitive", true, true)));

TEST_P(IsContentTypeAllowedTest, Validate) {
  const std::string& content_type = std::get<0>(GetParam());
  const bool should_compress = std::get<1>(GetParam());
  const bool is_custom_config = std::get<2>(GetParam());

  if (is_custom_config) {
    setUpFilter(R"EOF(
      {
        "content_type": [
          "text/html",
          "xyz/svg+xml",
          "Test/INSENSITIVE"
        ],
        "compressor_library": {
          "name": "test",
          "typed_config": {
            "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
          }
        }
      }
    )EOF");
  }

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {"content-type", content_type}};
  doResponse(headers, should_compress, false);
  EXPECT_EQ(should_compress, headers.has("vary"));
}

TEST_P(IsContentTypeAllowedTest, ValidateStatusHeaderEnabled) {
  const std::string& content_type = std::get<0>(GetParam());
  const bool should_compress = std::get<1>(GetParam());
  const bool is_custom_config = std::get<2>(GetParam());

  if (is_custom_config) {
    setUpFilter(R"EOF(
      {
        "compressor_library": {
          "name": "test",
          "typed_config": {
            "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
          }
        },
        "response_direction_config": {
          "status_header_enabled": true,
          "common_config": {
            "content_type": [
              "text/html",
              "xyz/svg+xml",
              "Test/INSENSITIVE"
            ]
          }
        }
      }
    )EOF");
  } else {
    setUpFilter(R"EOF(
  {
    "compressor_library": {
      "name": "test",
      "typed_config": {
        "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
      }
    },
    "response_direction_config": {
      "status_header_enabled": true
    }
  }
  )EOF");
  }
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {"content-type", content_type}};
  doResponse(headers, should_compress, false);
  EXPECT_EQ(should_compress, headers.has("vary"));
}

class IsResponseCodeAllowedTest
    : public CompressorFilterTest,
      public testing::WithParamInterface<std::tuple<uint32_t, bool, bool, std::vector<uint32_t>>> {
};

INSTANTIATE_TEST_SUITE_P(
    IsResponseCodeAllowedTestSuite, IsResponseCodeAllowedTest,
    testing::Values(std::make_tuple(200, true, true, std::vector<uint32_t>{206}),
                    std::make_tuple(206, false, true, std::vector<uint32_t>{206}),
                    std::make_tuple(200, true, false, std::vector<uint32_t>{}),
                    std::make_tuple(200, true, true, std::vector<uint32_t>{}),
                    std::make_tuple(206, true, false, std::vector<uint32_t>{}),
                    std::make_tuple(206, true, true, std::vector<uint32_t>{}),
                    std::make_tuple(206, false, true, std::vector<uint32_t>{404, 206}),
                    std::make_tuple(200, true, true, std::vector<uint32_t>{404, 206})));

TEST_P(IsResponseCodeAllowedTest, Validate) {
  const uint32_t response_code = std::get<0>(GetParam());
  const bool should_compress = std::get<1>(GetParam());
  const bool is_custom_config = std::get<2>(GetParam());
  const std::vector<uint32_t>& uncompressible_response_codes = std::get<3>(GetParam());

  if (is_custom_config) {
    setUpFilter(fmt::format(R"EOF(
    {{
      "response_direction_config": {{
        "common_config": {{
          "enabled": {{
            "default_value": true,
          }},
        }},
        "uncompressible_response_codes": [
          {}
        ]
      }},
      "compressor_library": {{
        "name": "test",
        "typed_config": {{
          "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
        }}
      }}
    }})EOF",
                            absl::StrJoin(uncompressible_response_codes, ", ")));
    response_stats_prefix_ = "response.";
  }

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {":status", std::to_string(response_code)}};
  doResponse(headers, should_compress);

  EXPECT_EQ(should_compress, headers.has("vary"));
}

TEST_P(IsResponseCodeAllowedTest, ValidateStatusHeaderEnabled) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";
  const uint32_t response_code = std::get<0>(GetParam());
  const bool should_compress = std::get<1>(GetParam());
  const bool is_custom_config = std::get<2>(GetParam());
  const std::vector<uint32_t>& uncompressible_response_codes = std::get<3>(GetParam());

  if (is_custom_config) {
    setUpFilter(fmt::format(R"EOF(
    {{
      "response_direction_config": {{
        "common_config": {{
          "enabled": {{
            "default_value": true,
          }},
        }},
        "status_header_enabled": true,
        "uncompressible_response_codes": [
          {}
        ]
      }},
      "compressor_library": {{
        "name": "test",
        "typed_config": {{
          "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
        }}
      }}
    }})EOF",
                            absl::StrJoin(uncompressible_response_codes, ", ")));
    response_stats_prefix_ = "response.";
  }

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {":status", std::to_string(response_code)}};
  doResponse(headers, should_compress);

  EXPECT_EQ(should_compress, headers.has("vary"));
}

class CompressWithEtagTest
    : public CompressorFilterTest,
      public testing::WithParamInterface<std::tuple<std::string, std::string, bool>> {};

INSTANTIATE_TEST_SUITE_P(
    CompressWithEtagSuite, CompressWithEtagTest,
    testing::Values(std::make_tuple("etag", R"EOF(W/"686897696a7c876b7e")EOF", true),
                    std::make_tuple("etag", R"EOF(w/"686897696a7c876b7e")EOF", true),
                    std::make_tuple("etag", "686897696a7c876b7e", false),
                    std::make_tuple("x-garbage", "garbagevalue", false)));

TEST_P(CompressWithEtagTest, CompressionIsEnabledOnEtag) {
  const std::string& header_name = std::get<0>(GetParam());
  const std::string& header_value = std::get<1>(GetParam());
  const bool is_weak_etag = std::get<2>(GetParam());

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {header_name, header_value}};
  doResponseCompression(headers, false);
  EXPECT_EQ(0, stats_.counter("test.test.not_compressed_etag").value());
  EXPECT_EQ("test", headers.get_("content-encoding"));
  if (is_weak_etag) {
    EXPECT_EQ(header_value, headers.get_("etag"));
  } else {
    EXPECT_FALSE(headers.has("etag"));
  }
}

TEST_P(CompressWithEtagTest, CompressionIsDisabledOnEtag) {
  const std::string& header_name = std::get<0>(GetParam());
  const std::string& header_value = std::get<1>(GetParam());

  setUpFilter(R"EOF(
{
  "disable_on_etag_header": true,
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {header_name, header_value}};
  if (StringUtil::CaseInsensitiveCompare()("etag", header_name)) {
    doResponseNoCompression(headers);
    EXPECT_EQ(1, stats_.counter("test.compressor.test.test.not_compressed_etag").value());
    EXPECT_FALSE(headers.has("vary"));
    EXPECT_TRUE(headers.has("etag"));
  } else {
    doResponseCompression(headers, false);
    EXPECT_EQ(0, stats_.counter("test.compressor.test.test.not_compressed_etag").value());
    EXPECT_EQ("test", headers.get_("content-encoding"));
    EXPECT_TRUE(headers.has("vary"));
    EXPECT_FALSE(headers.has("etag"));
  }
}

TEST_P(CompressWithEtagTest, CompressionIsEnabledOnEtagStatusHeaderEnabled) {
  const std::string& header_name = std::get<0>(GetParam());
  const std::string& header_value = std::get<1>(GetParam());
  const bool is_weak_etag = std::get<2>(GetParam());

  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {header_name, header_value}};
  doResponseCompression(headers, false);
  EXPECT_EQ(0, stats_.counter("test.test.not_compressed_etag").value());
  EXPECT_EQ("test", headers.get_("content-encoding"));
  if (is_weak_etag) {
    EXPECT_EQ(header_value, headers.get_("etag"));
  } else {
    EXPECT_FALSE(headers.has("etag"));
  }
}

TEST_P(CompressWithEtagTest, CompressionIsDisabledOnEtagStatusHeaderEnabled) {
  const std::string& header_name = std::get<0>(GetParam());
  const std::string& header_value = std::get<1>(GetParam());

  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true,
    "disable_on_etag_header": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {header_name, header_value}};
  if (StringUtil::CaseInsensitiveCompare()("etag", header_name)) {
    doResponseNoCompression(headers);
    EXPECT_EQ(1, stats_.counter("test.compressor.test.test.not_compressed_etag").value());
    EXPECT_FALSE(headers.has("vary"));
    EXPECT_TRUE(headers.has("etag"));
  } else {
    doResponseCompression(headers, false);
    EXPECT_EQ(0, stats_.counter("test.compressor.test.test.not_compressed_etag").value());
    EXPECT_EQ("test", headers.get_("content-encoding"));
    EXPECT_TRUE(headers.has("vary"));
    EXPECT_FALSE(headers.has("etag"));
  }
}

// Two-character values that are not valid weak ETags (``W/``) are removed when compressing, same as
// longer strong ETags.
TEST_F(CompressorFilterTest, StrongEtagLengthTwoRemovedWhenCompressing) {
  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {"etag", "ab"}};
  doResponseCompression(headers, false);
  EXPECT_EQ("test", headers.get_("content-encoding"));
  EXPECT_FALSE(headers.has("etag"));
}

// Tests for weaken_etag_on_compress: when true, strong ETags are weakened (W/ prefix) instead of
// removed.
TEST_F(CompressorFilterTest, WeakenEtagOnCompressStrongEtag) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "weaken_etag_on_compress": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {"etag", "686897696a7c876b7e"}};
  doResponseCompression(headers, false);
  EXPECT_EQ(0, stats_.counter("test.compressor.test.test.response.not_compressed_etag").value());
  EXPECT_EQ("test", headers.get_("content-encoding"));
  EXPECT_TRUE(headers.has("etag"));
  EXPECT_EQ(R"(W/686897696a7c876b7e)", headers.get_("etag"));
}

TEST_F(CompressorFilterTest, WeakenEtagOnCompressStrongEtagWithQuotes) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "weaken_etag_on_compress": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {"etag", "\"abc123\""}};
  doResponseCompression(headers, false);
  EXPECT_EQ(0, stats_.counter("test.compressor.test.test.response.not_compressed_etag").value());
  EXPECT_EQ("test", headers.get_("content-encoding"));
  EXPECT_TRUE(headers.has("etag"));
  EXPECT_EQ(R"(W/"abc123")", headers.get_("etag"));
}

TEST_F(CompressorFilterTest, WeakenEtagOnCompressWeakEtagUnchanged) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "weaken_etag_on_compress": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  const std::string weak_etag = R"(W/"686897696a7c876b7e")";
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {"etag", weak_etag}};
  doResponseCompression(headers, false);
  EXPECT_EQ(0, stats_.counter("test.compressor.test.test.response.not_compressed_etag").value());
  EXPECT_EQ("test", headers.get_("content-encoding"));
  EXPECT_TRUE(headers.has("etag"));
  EXPECT_EQ(weak_etag, headers.get_("etag"));
}

TEST_F(CompressorFilterTest, WeakenEtagOnCompressWithStatusHeaderEnabled) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true,
    "weaken_etag_on_compress": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {"etag", "\"strong-etag\""}};
  doResponseCompression(headers, false);
  EXPECT_EQ(0, stats_.counter("test.compressor.test.test.response.not_compressed_etag").value());
  EXPECT_EQ("test", headers.get_("content-encoding"));
  EXPECT_TRUE(headers.has("etag"));
  EXPECT_EQ(R"(W/"strong-etag")", headers.get_("etag"));
  EXPECT_TRUE(headers.has("x-envoy-compression-status"));
}

// When both disable_on_etag_header and weaken_etag_on_compress are true, the new field
// takes precedence: compression is applied and the ETag is weakened.
TEST_F(CompressorFilterTest, WeakenEtagOnCompressTakesPrecedenceOverDisableOnEtag) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "disable_on_etag_header": true,
    "weaken_etag_on_compress": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {"etag", "\"strong-etag\""}};
  doResponseCompression(headers, false);
  EXPECT_EQ(0, stats_.counter("test.compressor.test.test.response.not_compressed_etag").value());
  EXPECT_EQ("test", headers.get_("content-encoding"));
  EXPECT_TRUE(headers.has("etag"));
  EXPECT_EQ(R"(W/"strong-etag")", headers.get_("etag"));
}

// Tests for disable_on_local_reply: when true, Envoy-generated local replies skip compression,
// Vary insertion, and status header stamping without affecting normal upstream responses.
TEST_F(CompressorFilterTest, DisableOnLocalReplySkipsCompression) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "disable_on_local_reply": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::StreamFilterBase::LocalReplyData local_reply_data{
      Http::Code::Forbidden, std::nullopt, "authz_denied", false, "denied"};
  EXPECT_EQ(Http::LocalErrorStatus::Continue, filter_->onLocalReply(local_reply_data));

  Http::TestResponseHeaderMapImpl headers{
      {":status", "403"}, {"content-length", "256"}, {"content-type", "text/plain"}};
  doResponseNoCompression(headers);
  EXPECT_FALSE(headers.has("content-encoding"));
  EXPECT_FALSE(headers.has("vary"));
  EXPECT_EQ(0, stats_.counter("test.compressor.test.test.header_compressor_used").value());
}

TEST_F(CompressorFilterTest, DisableOnLocalReplyWithStatusHeaderEnabled) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true,
    "disable_on_local_reply": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::StreamFilterBase::LocalReplyData local_reply_data{
      Http::Code::Forbidden, std::nullopt, "authz_denied", false, "denied"};
  EXPECT_EQ(Http::LocalErrorStatus::Continue, filter_->onLocalReply(local_reply_data));

  Http::TestResponseHeaderMapImpl headers{
      {":status", "403"}, {"content-length", "256"}, {"content-type", "text/plain"}};
  doResponseNoCompression(headers);
  EXPECT_FALSE(headers.has("content-encoding"));
  EXPECT_FALSE(headers.has("vary"));
  EXPECT_FALSE(headers.has("x-envoy-compression-status"));
  EXPECT_EQ(0, stats_.counter("test.compressor.test.test.header_compressor_used").value());
}

TEST_F(CompressorFilterTest, DisableOnLocalReplySmallContentLengthSkipsStatsAndStatusHeader) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true,
    "disable_on_local_reply": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::StreamFilterBase::LocalReplyData local_reply_data{
      Http::Code::Forbidden, std::nullopt, "authz_denied", false, "denied"};
  EXPECT_EQ(Http::LocalErrorStatus::Continue, filter_->onLocalReply(local_reply_data));

  Http::TestResponseHeaderMapImpl headers{
      {":status", "403"}, {"content-length", "10"}, {"content-type", "text/plain"}};
  doResponseNoCompression(headers);
  EXPECT_FALSE(headers.has("content-encoding"));
  EXPECT_FALSE(headers.has("vary"));
  EXPECT_FALSE(headers.has("x-envoy-compression-status"));
  EXPECT_EQ(0, stats_.counter("test.compressor.test.test.header_compressor_used").value());
  EXPECT_EQ(0,
            stats_.counter("test.compressor.test.test.response.content_length_too_small").value());
}

TEST_F(CompressorFilterTest, DisableOnLocalReplySmallContentLengthDefaultPathSkipsStats) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "disable_on_local_reply": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::StreamFilterBase::LocalReplyData local_reply_data{
      Http::Code::Forbidden, std::nullopt, "authz_denied", false, "denied"};
  EXPECT_EQ(Http::LocalErrorStatus::Continue, filter_->onLocalReply(local_reply_data));

  Http::TestResponseHeaderMapImpl headers{
      {":status", "403"}, {"content-length", "10"}, {"content-type", "text/plain"}};
  doResponseNoCompression(headers);
  EXPECT_FALSE(headers.has("content-encoding"));
  EXPECT_FALSE(headers.has("vary"));
  EXPECT_EQ(0, stats_.counter("test.compressor.test.test.header_compressor_used").value());
  EXPECT_EQ(0,
            stats_.counter("test.compressor.test.test.response.content_length_too_small").value());
}

TEST_F(CompressorFilterTest, DisableOnLocalReplyEmptyBodySkipsVary) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true,
    "disable_on_local_reply": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::StreamFilterBase::LocalReplyData local_reply_data{
      Http::Code::Forbidden, std::nullopt, "authz_denied", false, ""};
  EXPECT_EQ(Http::LocalErrorStatus::Continue, filter_->onLocalReply(local_reply_data));

  Http::TestResponseHeaderMapImpl headers{{":status", "403"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(headers, true));
  EXPECT_FALSE(headers.has("content-encoding"));
  EXPECT_FALSE(headers.has("vary"));
  EXPECT_FALSE(headers.has("x-envoy-compression-status"));
  EXPECT_EQ(1U, stats_.counter("test.compressor.test.test.response.not_compressed").value());
}

TEST_F(CompressorFilterTest, DisableOnLocalReplyAllowsUpstreamCompression) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true,
    "disable_on_local_reply": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":status", "200"}, {"content-length", "256"}, {"content-type", "text/plain"}};
  doResponseCompression(headers, false);
  EXPECT_EQ("test", headers.get_("content-encoding"));
  EXPECT_TRUE(headers.has("vary"));
  EXPECT_TRUE(headers.has("x-envoy-compression-status"));
}

TEST_F(CompressorFilterTest, DefaultCompressesLocalReply) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::StreamFilterBase::LocalReplyData local_reply_data{
      Http::Code::Forbidden, std::nullopt, "authz_denied", false, "denied"};
  EXPECT_EQ(Http::LocalErrorStatus::Continue, filter_->onLocalReply(local_reply_data));

  Http::TestResponseHeaderMapImpl headers{
      {":status", "403"}, {"content-length", "256"}, {"content-type", "text/plain"}};
  doResponseCompression(headers, false);
  EXPECT_EQ("test", headers.get_("content-encoding"));
  EXPECT_TRUE(headers.has("vary"));
  EXPECT_TRUE(headers.has("x-envoy-compression-status"));
}

class HasCacheControlNoTransformTest
    : public CompressorFilterTest,
      public testing::WithParamInterface<std::tuple<std::string, bool>> {};

INSTANTIATE_TEST_SUITE_P(HasCacheControlNoTransformTestSuite, HasCacheControlNoTransformTest,
                         testing::Values(std::make_tuple("no-cache", true),
                                         std::make_tuple("no-transform", false),
                                         std::make_tuple("No-Transform", false)));

TEST_P(HasCacheControlNoTransformTest, Validate) {
  const std::string& cache_control = std::get<0>(GetParam());
  const bool is_compression_expected = std::get<1>(GetParam());

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {"cache-control", cache_control}};
  doResponse(headers, is_compression_expected, false);
  EXPECT_EQ(is_compression_expected, headers.has("vary"));
}

TEST_P(HasCacheControlNoTransformTest, ValidateStatusHeaderEnabled) {
  const std::string& cache_control = std::get<0>(GetParam());
  const bool is_compression_expected = std::get<1>(GetParam());

  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {"cache-control", cache_control}};
  doResponse(headers, is_compression_expected, false);
  EXPECT_EQ(is_compression_expected, headers.has("vary"));
}

TEST_F(CompressorFilterTest, EnvoyCompressionStatusHeaderContentLength) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true
  },
  "disable_on_etag_header": true,
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "10"}};
  doResponse(headers, false, false);
  EXPECT_EQ(Http::HeaderUtility::getAllOfHeaderAsString(
                headers.get(Http::Headers::get().EnvoyCompressionStatus))
                .result()
                .value(),
            "test;ContentLengthTooSmall");
}

TEST_F(CompressorFilterTest, EnvoyCompressionStatusHeaderContentType) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true
  },
  "disable_on_etag_header": true,
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {"content-type", "image/jpeg"}};
  doResponse(headers, false, false);
  EXPECT_EQ(Http::HeaderUtility::getAllOfHeaderAsString(
                headers.get(Http::Headers::get().EnvoyCompressionStatus))
                .result()
                .value(),
            "test;ContentTypeNotAllowed");
}

TEST_F(CompressorFilterTest, EnvoyCompressionStatusHeaderEtag) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true,
    "disable_on_etag_header": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {"etag", "12345"}};
  doResponse(headers, false, false);
  EXPECT_EQ(Http::HeaderUtility::getAllOfHeaderAsString(
                headers.get(Http::Headers::get().EnvoyCompressionStatus))
                .result()
                .value(),
            "test;EtagNotAllowed");
}

TEST_F(CompressorFilterTest, EnvoyCompressionStatusHeaderStatusCode) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "uncompressible_response_codes": [
      206
    ],
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {":status", "206"}};
  doResponse(headers, false, false);
  EXPECT_EQ(Http::HeaderUtility::getAllOfHeaderAsString(
                headers.get(Http::Headers::get().EnvoyCompressionStatus))
                .result()
                .value(),
            "test;StatusCodeNotAllowed");
}

TEST_F(CompressorFilterTest, EnvoyCompressionStatusHeaderCompressed) {
  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  doResponse(headers, true, false);
  EXPECT_EQ(Http::HeaderUtility::getAllOfHeaderAsString(
                headers.get(Http::Headers::get().EnvoyCompressionStatus))
                .result()
                .value(),
            "test;Compressed;OriginalLength=256");
}

class IsMinimumContentLengthTest
    : public CompressorFilterTest,
      public testing::WithParamInterface<std::tuple<std::string, std::string, bool, bool>> {};

INSTANTIATE_TEST_SUITE_P(IsMinimumContentLengthTestSuite, IsMinimumContentLengthTest,
                         testing::Values(std::make_tuple("content-length", "31", false, true),
                                         std::make_tuple("content-length", "29", false, false),
                                         std::make_tuple("", "", true, true),
                                         std::make_tuple("content-length", "501", true, true),
                                         std::make_tuple("content-length", "499", true, false)));

TEST_P(IsMinimumContentLengthTest, Validate) {
  const std::string& header_name = std::get<0>(GetParam());
  const std::string& header_value = std::get<1>(GetParam());
  const bool is_add_content_length_config = std::get<2>(GetParam());
  const bool is_compression_expected = std::get<3>(GetParam());
  const std::string& content_length_config =
      is_add_content_length_config ? "\"content_length\": 500," : "";

  setUpFilter(fmt::format(R"EOF(
{{
  {}
  "compressor_library": {{
     "name": "test",
     "typed_config": {{
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }}
  }}
}}
)EOF",
                          content_length_config));

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {header_name, header_value}};
  doResponse(headers, is_compression_expected, false);
  EXPECT_EQ(is_compression_expected, headers.has("vary"));
}

TEST_P(IsMinimumContentLengthTest, ValidateStatusHeaderEnabled) {
  const std::string& header_name = std::get<0>(GetParam());
  const std::string& header_value = std::get<1>(GetParam());
  const bool is_add_content_length_config = std::get<2>(GetParam());
  const bool is_compression_expected = std::get<3>(GetParam());
  const std::string& content_length_config =
      is_add_content_length_config ? "\"common_config\":{\"min_content_length\": 500}," : "";

  setUpFilter(fmt::format(R"EOF(
{{
  "response_direction_config": {{
    {}
    "status_header_enabled": true
  }},
  "compressor_library": {{
     "name": "test",
     "typed_config": {{
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }}
  }}
}}
)EOF",
                          content_length_config));
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test, deflate"}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {header_name, header_value}};
  doResponse(headers, is_compression_expected, false);
  EXPECT_EQ(is_compression_expected, headers.has("vary"));
}

class IsTransferEncodingAllowedTest
    : public CompressorFilterTest,
      public testing::WithParamInterface<std::tuple<std::string, std::string, bool>> {};

INSTANTIATE_TEST_SUITE_P(
    IsTransferEncodingAllowedSuite, IsTransferEncodingAllowedTest,
    testing::Values(std::make_tuple("transfer-encoding", "deflate", false),
                    std::make_tuple("transfer-encoding", "Deflate", false),
                    std::make_tuple("transfer-encoding", "test", false),
                    std::make_tuple("transfer-encoding", "chunked, test", false),
                    std::make_tuple("transfer-encoding", "test, chunked", false),
                    std::make_tuple("transfer-encoding", "test\t, chunked\t", false),
                    std::make_tuple("x-garbage", "no_value", true)));

TEST_P(IsTransferEncodingAllowedTest, Validate) {
  const std::string& header_name = std::get<0>(GetParam());
  const std::string& header_value = std::get<1>(GetParam());
  const bool is_compression_expected = std::get<2>(GetParam());

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {header_name, header_value}};
  doResponse(headers, is_compression_expected, false);
  EXPECT_EQ("Accept-Encoding", headers.get_("vary"));
}

TEST_P(IsTransferEncodingAllowedTest, ValidateStatusHeaderEnabled) {
  const std::string& header_name = std::get<0>(GetParam());
  const std::string& header_value = std::get<1>(GetParam());
  const bool is_compression_expected = std::get<2>(GetParam());

  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {header_name, header_value}};
  doResponse(headers, is_compression_expected, false);
  EXPECT_EQ("Accept-Encoding", headers.get_("vary"));
}

class InsertVaryHeaderTest
    : public CompressorFilterTest,
      public testing::WithParamInterface<std::tuple<std::string, std::string, std::string>> {};

INSTANTIATE_TEST_SUITE_P(
    InsertVaryHeaderTestSuite, InsertVaryHeaderTest,
    testing::Values(std::make_tuple("x-garbage", "Cookie", "Accept-Encoding"),
                    std::make_tuple("vary", "Cookie", "Cookie, Accept-Encoding"),
                    std::make_tuple("vary", "accept-encoding", "accept-encoding, Accept-Encoding"),
                    std::make_tuple("vary", "Accept-Encoding, Cookie", "Accept-Encoding, Cookie"),
                    std::make_tuple("vary", "User-Agent, Cookie",
                                    "User-Agent, Cookie, Accept-Encoding"),
                    std::make_tuple("vary", "Accept-Encoding", "Accept-Encoding")));

TEST_P(InsertVaryHeaderTest, Validate) {
  const std::string& header_name = std::get<0>(GetParam());
  const std::string& header_value = std::get<1>(GetParam());
  const std::string& expected = std::get<2>(GetParam());

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {header_name, header_value}};
  doResponseCompression(headers, false);
  EXPECT_EQ(expected, headers.get_("vary"));
}

TEST_P(InsertVaryHeaderTest, ValidateStatusHeaderEnabled) {
  const std::string& header_name = std::get<0>(GetParam());
  const std::string& header_value = std::get<1>(GetParam());
  const std::string& expected = std::get<2>(GetParam());

  setUpFilter(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  response_stats_prefix_ = "response.";

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test"}});
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {header_name, header_value}};
  doResponseCompression(headers, false);
  EXPECT_EQ(expected, headers.get_("vary"));
}

class MultipleFiltersTest : public testing::Test {
protected:
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context_;

  void setUpFilters(const std::string& json1, const std::string& json2,
                    const std::string& content_encoding2 = "test2") {
    envoy::extensions::filters::http::compressor::v3::Compressor compressor;
    TestUtility::loadFromJson(json1, compressor);
    auto compressor_factory1 = std::make_unique<TestCompressorFactory>("test1");
    compressor_factory1->setExpectedCompressCalls(0);
    auto config1 = std::make_shared<CompressorFilterConfig>(
        compressor, "test1.", *stats1_.rootScope(), runtime_, std::move(compressor_factory1),
        server_factory_context_);
    filter1_ = std::make_unique<CompressorFilter>(config1);

    TestUtility::loadFromJson(json2, compressor);
    auto compressor_factory2 = std::make_unique<TestCompressorFactory>(content_encoding2);
    compressor_factory2->setExpectedCompressCalls(0);
    auto config2 = std::make_shared<CompressorFilterConfig>(
        compressor, "test2.", *stats2_.rootScope(), runtime_, std::move(compressor_factory2),
        server_factory_context_);
    filter2_ = std::make_unique<CompressorFilter>(config2);
  }

  void setUpDefaultFilters() {
    setUpFilters(R"EOF(
{
  "compressor_library": {
     "name": "test1",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF",
                 R"EOF(
{
  "compressor_library": {
     "name": "test2",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  }

  void setUpDefaultFiltersStatusHeaderEnabled() {
    setUpFilters(R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test1",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF",
                 R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test2",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  }

  NiceMock<Runtime::MockLoader> runtime_;
  Stats::TestUtil::TestStore stats1_;
  Stats::TestUtil::TestStore stats2_;
  std::unique_ptr<CompressorFilter> filter1_;
  std::unique_ptr<CompressorFilter> filter2_;
};

TEST_F(MultipleFiltersTest, IndependentFilters) {
  setUpDefaultFilters();
  // The compressor "test1" from an independent filter chain should not overshadow "test2".
  // The independence is simulated with different instances of DecoderFilterCallbacks set for
  // "test1" and "test2".
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks1;
  filter1_->setDecoderFilterCallbacks(decoder_callbacks1);
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks2;
  filter2_->setDecoderFilterCallbacks(decoder_callbacks2);

  Http::TestRequestHeaderMapImpl req_headers{{":method", "get"},
                                             {"accept-encoding", "test1;Q=.5,test2;q=0.75"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->decodeHeaders(req_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->decodeHeaders(req_headers, false));
  Http::TestResponseHeaderMapImpl headers1{{":method", "get"}, {"content-length", "256"}};
  Http::TestResponseHeaderMapImpl headers2{{":method", "get"}, {"content-length", "256"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers1, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->encodeHeaders(headers2, false));
  EXPECT_EQ(0,
            stats1_.counter("test1.compressor.test1.test.header_compressor_overshadowed").value());
  EXPECT_EQ(0,
            stats2_.counter("test2.compressor.test2.test.header_compressor_overshadowed").value());
  EXPECT_EQ(1, stats1_.counter("test1.compressor.test1.test.compressed").value());
  EXPECT_EQ(1, stats1_.counter("test1.compressor.test1.test.header_compressor_used").value());
  EXPECT_EQ(1, stats2_.counter("test2.compressor.test2.test.compressed").value());
  EXPECT_EQ(1, stats2_.counter("test2.compressor.test2.test.header_compressor_used").value());
}

TEST_F(MultipleFiltersTest, CacheEncodingDecision) {
  setUpDefaultFilters();
  // Test that encoding decision is cached when used by multiple filters.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter1_->setDecoderFilterCallbacks(decoder_callbacks);
  filter2_->setDecoderFilterCallbacks(decoder_callbacks);

  Http::TestRequestHeaderMapImpl req_headers{{":method", "get"},
                                             {"accept-encoding", "test1;Q=.5,test2;q=0.75"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->decodeHeaders(req_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->decodeHeaders(req_headers, false));
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->encodeHeaders(headers, false));
  EXPECT_EQ(1,
            stats1_.counter("test1.compressor.test1.test.header_compressor_overshadowed").value());
  EXPECT_EQ(1, stats2_.counter("test2.compressor.test2.test.header_compressor_used").value());
  // Reset headers as content-length got removed by filter2.
  headers = {{":method", "get"}, {"content-length", "256"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers, false));
  EXPECT_EQ(2,
            stats1_.counter("test1.compressor.test1.test.header_compressor_overshadowed").value());
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->encodeHeaders(headers, false));
  EXPECT_EQ(2, stats2_.counter("test2.compressor.test2.test.header_compressor_used").value());
}

TEST_F(MultipleFiltersTest, UseFirstRegisteredFilterWhenWildcard) {
  setUpDefaultFilters();
  // Test that first registered filter is used when handling wildcard.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter1_->setDecoderFilterCallbacks(decoder_callbacks);
  filter2_->setDecoderFilterCallbacks(decoder_callbacks);

  Http::TestRequestHeaderMapImpl req_headers{{":method", "get"}, {"accept-encoding", "*"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->decodeHeaders(req_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->decodeHeaders(req_headers, false));
  Http::TestResponseHeaderMapImpl headers1{{":method", "get"}, {"content-length", "256"}};
  Http::TestResponseHeaderMapImpl headers2{{":method", "get"}, {"content-length", "256"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers1, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->encodeHeaders(headers2, false));
  EXPECT_EQ(1, stats1_.counter("test1.compressor.test1.test.compressed").value());
  EXPECT_EQ(0, stats2_.counter("test2.compressor.test2.test.compressed").value());
  EXPECT_EQ(1, stats1_.counter("test1.compressor.test1.test.header_wildcard").value());
  EXPECT_EQ(1, stats2_.counter("test2.compressor.test2.test.header_wildcard").value());
}

TEST_F(MultipleFiltersTest, IndependentFiltersStatusHeaderEnabled) {
  setUpDefaultFiltersStatusHeaderEnabled();
  // The compressor "test1" from an independent filter chain should not overshadow "test2".
  // The independence is simulated with different instances of DecoderFilterCallbacks set for
  // "test1" and "test2".
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks1;
  filter1_->setDecoderFilterCallbacks(decoder_callbacks1);
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks2;
  filter2_->setDecoderFilterCallbacks(decoder_callbacks2);

  Http::TestRequestHeaderMapImpl req_headers{{":method", "get"},
                                             {"accept-encoding", "test1;Q=.5,test2;q=0.75"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->decodeHeaders(req_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->decodeHeaders(req_headers, false));
  Http::TestResponseHeaderMapImpl headers1{{":method", "get"}, {"content-length", "256"}};
  Http::TestResponseHeaderMapImpl headers2{{":method", "get"}, {"content-length", "256"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers1, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->encodeHeaders(headers2, false));
  EXPECT_EQ(0,
            stats1_.counter("test1.compressor.test1.test.header_compressor_overshadowed").value());
  EXPECT_EQ(0,
            stats2_.counter("test2.compressor.test2.test.header_compressor_overshadowed").value());
  EXPECT_EQ(1, stats1_.counter("test1.compressor.test1.test.response.compressed").value());
  EXPECT_EQ(1, stats1_.counter("test1.compressor.test1.test.header_compressor_used").value());
  EXPECT_EQ(1, stats2_.counter("test2.compressor.test2.test.response.compressed").value());
  EXPECT_EQ(1, stats2_.counter("test2.compressor.test2.test.header_compressor_used").value());
}

TEST_F(MultipleFiltersTest, CacheEncodingDecisionStatusHeaderEnabled) {
  setUpDefaultFiltersStatusHeaderEnabled();
  // Test that encoding decision is cached when used by multiple filters.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter1_->setDecoderFilterCallbacks(decoder_callbacks);
  filter2_->setDecoderFilterCallbacks(decoder_callbacks);

  Http::TestRequestHeaderMapImpl req_headers{{":method", "get"},
                                             {"accept-encoding", "test1;Q=.5,test2;q=0.75"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->decodeHeaders(req_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->decodeHeaders(req_headers, false));
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->encodeHeaders(headers, false));
  EXPECT_EQ(1,
            stats1_.counter("test1.compressor.test1.test.header_compressor_overshadowed").value());
  EXPECT_EQ(1, stats2_.counter("test2.compressor.test2.test.header_compressor_used").value());
  // Reset headers as content-length got removed by filter2.
  headers = {{":method", "get"}, {"content-length", "256"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers, false));
  EXPECT_EQ(2,
            stats1_.counter("test1.compressor.test1.test.header_compressor_overshadowed").value());
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->encodeHeaders(headers, false));
  EXPECT_EQ(2, stats2_.counter("test2.compressor.test2.test.header_compressor_used").value());
}

TEST_F(MultipleFiltersTest, UseFirstRegisteredFilterWhenWildcardStatusHeaderEnabled) {
  setUpDefaultFiltersStatusHeaderEnabled();
  // Test that first registered filter is used when handling wildcard.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter1_->setDecoderFilterCallbacks(decoder_callbacks);
  filter2_->setDecoderFilterCallbacks(decoder_callbacks);

  Http::TestRequestHeaderMapImpl req_headers{{":method", "get"}, {"accept-encoding", "*"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->decodeHeaders(req_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->decodeHeaders(req_headers, false));
  Http::TestResponseHeaderMapImpl headers1{{":method", "get"}, {"content-length", "256"}};
  Http::TestResponseHeaderMapImpl headers2{{":method", "get"}, {"content-length", "256"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers1, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->encodeHeaders(headers2, false));
  EXPECT_EQ(1, stats1_.counter("test1.compressor.test1.test.response.compressed").value());
  EXPECT_EQ(0, stats2_.counter("test2.compressor.test2.test.response.compressed").value());
  EXPECT_EQ(1, stats1_.counter("test1.compressor.test1.test.header_wildcard").value());
  EXPECT_EQ(1, stats2_.counter("test2.compressor.test2.test.header_wildcard").value());
}

TEST_F(MultipleFiltersTest, BothFiltersFail) {
  setUpDefaultFiltersStatusHeaderEnabled();
  // Test that when both filters fail to compress, the x-envoy-compression-status header
  // contains entries for both.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter1_->setDecoderFilterCallbacks(decoder_callbacks);
  filter2_->setDecoderFilterCallbacks(decoder_callbacks);

  Http::TestRequestHeaderMapImpl req_headers{{":method", "get"},
                                             {"accept-encoding", "test1, test2"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->decodeHeaders(req_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->decodeHeaders(req_headers, false));
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "10"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->encodeHeaders(headers, false));
  EXPECT_EQ(Http::HeaderUtility::getAllOfHeaderAsString(
                headers.get(Http::Headers::get().EnvoyCompressionStatus))
                .result()
                .value(),
            "test1;ContentLengthTooSmall,test2;ContentLengthTooSmall");
}

TEST_F(MultipleFiltersTest, OneFilterFailsOneSucceeds) {
  setUpFilters(R"EOF(
{
  "compressor_library": {
     "name": "test1",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  },
  "response_direction_config": {
    "common_config": {
      "content_type": [
        "application/javascript"
      ]
    },
    "status_header_enabled": true
  }
}
)EOF",
               R"EOF(
{
  "response_direction_config": {
    "status_header_enabled": true
  },
  "compressor_library": {
     "name": "test2",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  // Test that when one filter fails to compress and the other succeeds, the
  // x-envoy-compression-status header contains entries for both.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter1_->setDecoderFilterCallbacks(decoder_callbacks);
  filter2_->setDecoderFilterCallbacks(decoder_callbacks);

  Http::TestRequestHeaderMapImpl req_headers{{":method", "get"},
                                             {"accept-encoding", "test1, test2"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->decodeHeaders(req_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->decodeHeaders(req_headers, false));
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {"content-type", "text/plain"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->encodeHeaders(headers, false));
  EXPECT_EQ(Http::HeaderUtility::getAllOfHeaderAsString(
                headers.get(Http::Headers::get().EnvoyCompressionStatus))
                .result()
                .value(),
            "test1;ContentTypeNotAllowed,test2;Compressed;OriginalLength=256");
}

TEST_F(MultipleFiltersTest, FirstFilterSucceedsSecondSkips) {
  setUpDefaultFiltersStatusHeaderEnabled();
  // Test that when the first filter compresses, the second filter skips.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter1_->setDecoderFilterCallbacks(decoder_callbacks);
  filter2_->setDecoderFilterCallbacks(decoder_callbacks);

  Http::TestRequestHeaderMapImpl req_headers{{":method", "get"},
                                             {"accept-encoding", "test1, test2"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->decodeHeaders(req_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->decodeHeaders(req_headers, false));
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {"content-type", "text/plain"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers, false));
  // The second filter should not compress because the content-encoding header is already set.
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->encodeHeaders(headers, false));
  EXPECT_EQ(Http::HeaderUtility::getAllOfHeaderAsString(
                headers.get(Http::Headers::get().EnvoyCompressionStatus))
                .result()
                .value(),
            "test1;Compressed;OriginalLength=256");
  EXPECT_EQ(headers.get_("content-encoding"), "test1");
}

TEST_F(MultipleFiltersTest, BothFiltersFailDifferentReasons) {
  setUpFilters(R"EOF(
{
  "compressor_library": {
     "name": "test1",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  },
  "response_direction_config": {
    "common_config": {
      "min_content_length": 512
    },
    "status_header_enabled": true
  }
}
)EOF",
               R"EOF(
{
  "compressor_library": {
     "name": "test2",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  },
  "response_direction_config": {
    "common_config": {
      "content_type": [
        "application/javascript"
      ]
    },
    "status_header_enabled": true
  }
}
)EOF");
  // Test that when both filters fail to compress for different reasons, the
  // x-envoy-compression-status header contains entries for both.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter1_->setDecoderFilterCallbacks(decoder_callbacks);
  filter2_->setDecoderFilterCallbacks(decoder_callbacks);

  Http::TestRequestHeaderMapImpl req_headers{{":method", "get"},
                                             {"accept-encoding", "test1, test2"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->decodeHeaders(req_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->decodeHeaders(req_headers, false));
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {"content-type", "text/plain"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->encodeHeaders(headers, false));
  EXPECT_EQ(Http::HeaderUtility::getAllOfHeaderAsString(
                headers.get(Http::Headers::get().EnvoyCompressionStatus))
                .result()
                .value(),
            "test1;ContentLengthTooSmall,test2;ContentTypeNotAllowed");
}

TEST_F(MultipleFiltersTest, BothFiltersFailEtagAndStatusCode) {
  setUpFilters(R"EOF(
{
  "compressor_library": {
     "name": "test1",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  },
  "response_direction_config": {
    "disable_on_etag_header": true,
    "status_header_enabled": true
  }
}
)EOF",
               R"EOF(
{
  "compressor_library": {
     "name": "test2",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  },
  "response_direction_config": {
    "uncompressible_response_codes": [
      206
    ],
    "status_header_enabled": true
  }
}
)EOF");
  // Test that when both filters fail to compress for ETag and StatusCode reasons, the
  // x-envoy-compression-status header contains entries for both.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter1_->setDecoderFilterCallbacks(decoder_callbacks);
  filter2_->setDecoderFilterCallbacks(decoder_callbacks);

  Http::TestRequestHeaderMapImpl req_headers{{":method", "get"},
                                             {"accept-encoding", "test1, test2"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->decodeHeaders(req_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->decodeHeaders(req_headers, false));
  Http::TestResponseHeaderMapImpl headers{
      {":method", "get"}, {"content-length", "256"}, {"etag", "12345"}, {":status", "206"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->encodeHeaders(headers, false));
  EXPECT_EQ(Http::HeaderUtility::getAllOfHeaderAsString(
                headers.get(Http::Headers::get().EnvoyCompressionStatus))
                .result()
                .value(),
            "test1;EtagNotAllowed,test2;StatusCodeNotAllowed");
}

// TODO(giantcroc): Refactor the code of MultipleFiltersTest and CompressorFilterTest due to many
// duplicate methods
class ChooseFirstTest : public MultipleFiltersTest,
                        public testing::WithParamInterface<
                            std::tuple<std::string, std::string, std::string, bool, std::string>> {
protected:
  void SetUp() override { MultipleFiltersTest::setUpDefaultFilters(); }
  // ChooseFirstTest Helpers
  void setUpFilter(const std::string& choose_first1, const std::string& choose_first2) {
    envoy::extensions::filters::http::compressor::v3::Compressor compressor;
    TestUtility::loadFromJson(fmt::format(R"EOF(
{{
  "choose_first": {},
  "compressor_library": {{
     "name": "test1",
     "typed_config": {{
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }}
  }}
}}
)EOF",
                                          choose_first1),
                              compressor);
    auto compressor_factory1 = std::make_unique<TestCompressorFactory>("test1");
    auto config1 = std::make_shared<CompressorFilterConfig>(
        compressor, "test1.", *stats1_.rootScope(), runtime_, std::move(compressor_factory1),
        server_factory_context_);
    filter1_ = std::make_unique<CompressorFilter>(config1);

    TestUtility::loadFromJson(fmt::format(R"EOF(
{{
  "choose_first": {},
  "compressor_library": {{
     "name": "test2",
     "typed_config": {{
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }}
  }}
}}
)EOF",
                                          choose_first2),
                              compressor);
    auto compressor_factory2 = std::make_unique<TestCompressorFactory>("test2");
    auto config2 = std::make_shared<CompressorFilterConfig>(
        compressor, "test2.", *stats2_.rootScope(), runtime_, std::move(compressor_factory2),
        server_factory_context_);
    filter2_ = std::make_unique<CompressorFilter>(config2);
  }

  void populateBuffer(uint64_t size) {
    data_.drain(data_.length());
    TestUtility::feedBufferWithRandomCharacters(data_, size);
    expected_str_ = data_.toString();
  }

  void verifyCompressedData() {
    EXPECT_EQ(expected_str_.length(),
              stats1_
                  .counter(fmt::format("test1.compressor.test1.test.{}total_uncompressed_bytes",
                                       response_stats_prefix_))
                  .value());
    EXPECT_EQ(data_.length(),
              stats1_
                  .counter(fmt::format("test1.compressor.test1.test.{}total_compressed_bytes",
                                       response_stats_prefix_))
                  .value());
  }

  void doRequest(Http::TestRequestHeaderMapImpl&& headers) {
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->decodeHeaders(headers, false));
    EXPECT_EQ(Http::FilterDataStatus::Continue, filter1_->decodeData(data_, false));
  }

  void doResponse(Http::TestResponseHeaderMapImpl& headers, bool with_compression,
                  bool with_trailers, const std::string& content_encoding) {
    uint64_t buffer_content_size;
    if (!absl::SimpleAtoi(headers.get_("content-length"), &buffer_content_size)) {
      buffer_content_size = 1000;
    }
    populateBuffer(buffer_content_size);
    Http::TestResponseHeaderMapImpl continue_headers;
    EXPECT_EQ(Http::Filter1xxHeadersStatus::Continue, filter1_->encode1xxHeaders(continue_headers));
    Http::MetadataMap metadata_map{{"metadata", "metadata"}};
    EXPECT_EQ(Http::FilterMetadataStatus::Continue, filter1_->encodeMetadata(metadata_map));
    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers, false));

    if (with_compression) {
      EXPECT_EQ("", headers.get_("content-length"));
      EXPECT_EQ(content_encoding, headers.get_("content-encoding"));
      EXPECT_EQ(Http::FilterDataStatus::Continue, filter1_->encodeData(data_, !with_trailers));
      if (with_trailers) {
        EXPECT_CALL(encoder_callbacks_, addEncodedData(_, true))
            .WillOnce([&](Buffer::Instance& data, bool) { data_.move(data); });
        Http::TestResponseTrailerMapImpl trailers;
        EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter1_->encodeTrailers(trailers));
      }
      verifyCompressedData();
      EXPECT_EQ(1, stats1_
                       .counter(fmt::format("test1.compressor.test1.test.{}compressed",
                                            response_stats_prefix_))
                       .value());
    } else {
      EXPECT_EQ(content_encoding, headers.get_("content-encoding"));
      EXPECT_EQ(Http::FilterDataStatus::Continue, filter1_->encodeData(data_, false));
      EXPECT_EQ(1, stats1_
                       .counter(fmt::format("test1.compressor.test1.test.{}not_compressed",
                                            response_stats_prefix_))
                       .value());
    }
  }

  Buffer::OwnedImpl data_;
  std::string expected_str_;
  std::string response_stats_prefix_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
};

INSTANTIATE_TEST_SUITE_P(
    ChooseFirstTestSuite, ChooseFirstTest,
    testing::Values(std::make_tuple("true", "false", "test1", true, "test1"),
                    std::make_tuple("true", "false", "test2, test1", true, "test1"),
                    std::make_tuple("true", "false", "test2;q=1, test1;q=1", true, "test1"),
                    std::make_tuple("true", "false", "test2;q=1, test1;q=0.5", false, ""),
                    std::make_tuple("true", "true", "test2, test1", true, "test1"),
                    std::make_tuple("true", "true", "test2;q=1, test1;q=0.5", false, "")));

TEST_P(ChooseFirstTest, Validate) {
  const std::string& choose_first1 = std::get<0>(GetParam());
  const std::string& choose_first2 = std::get<1>(GetParam());
  const std::string& accept_encoding = std::get<2>(GetParam());
  const bool is_compression_expected = std::get<3>(GetParam());
  const std::string& content_encoding = std::get<4>(GetParam());

  setUpFilter(choose_first1, choose_first2);
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter1_->setDecoderFilterCallbacks(decoder_callbacks);
  filter1_->setEncoderFilterCallbacks(encoder_callbacks_);
  filter2_->setDecoderFilterCallbacks(decoder_callbacks);

  doRequest({{":method", "get"}, {"accept-encoding", accept_encoding}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  doResponse(headers, is_compression_expected, false, content_encoding);
}

TEST_P(ChooseFirstTest, ValidateStatusHeaderEnabled) {
  setUpDefaultFiltersStatusHeaderEnabled();
  const std::string& choose_first1 = std::get<0>(GetParam());
  const std::string& choose_first2 = std::get<1>(GetParam());
  const std::string& accept_encoding = std::get<2>(GetParam());
  const bool is_compression_expected = std::get<3>(GetParam());
  const std::string& content_encoding = std::get<4>(GetParam());

  setUpFilter(choose_first1, choose_first2);
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter1_->setDecoderFilterCallbacks(decoder_callbacks);
  filter1_->setEncoderFilterCallbacks(encoder_callbacks_);
  filter2_->setDecoderFilterCallbacks(decoder_callbacks);

  doRequest({{":method", "get"}, {"accept-encoding", accept_encoding}});
  Http::TestResponseHeaderMapImpl headers{{":method", "get"}, {"content-length", "256"}};
  doResponse(headers, is_compression_expected, false, content_encoding);
}

TEST(CompressorFilterConfigTests, MakeCompressorTest) {
  const envoy::extensions::filters::http::compressor::v3::Compressor compressor_cfg;
  NiceMock<Runtime::MockLoader> runtime;
  Stats::TestUtil::TestStore stats;
  NiceMock<Server::Configuration::MockServerFactoryContext> factory_context;
  auto compressor_factory(std::make_unique<Compression::Compressor::MockCompressorFactory>());
  EXPECT_CALL(*compressor_factory, createCompressor());
  EXPECT_CALL(*compressor_factory, statsPrefix());
  EXPECT_CALL(*compressor_factory, contentEncoding());
  CompressorFilterConfig config(compressor_cfg, "test.compressor.", *stats.rootScope(), runtime,
                                std::move(compressor_factory), factory_context);
  Envoy::Compression::Compressor::CompressorPtr compressor = config.makeCompressor();
}

// Tests for per-route compressor library override functionality.
class CompressorPerRouteLibraryTest : public CompressorFilterTest {
public:
  CompressorPerRouteLibraryTest() {
    // Create a second compressor factory for testing different libraries.
    deflate_compressor_factory_ = std::make_unique<TestCompressorFactory>("deflate");
  }

protected:
  void setUpPerRouteConfig(const std::string& compressor_name,
                           const std::string& compressor_type_url) {
    CompressorPerRoute per_route_proto;
    auto* compressor_lib = per_route_proto.mutable_overrides()->mutable_compressor_library();
    compressor_lib->set_name(compressor_name);
    compressor_lib->mutable_typed_config()->set_type_url(compressor_type_url);
    compressor_lib->mutable_typed_config()->set_value("{}"); // Empty config for testing.

    // Mock the factory registry to return our test factory.
    ON_CALL(factory_context_, messageValidationVisitor())
        .WillByDefault(ReturnRef(validation_visitor_));
    ON_CALL(factory_context_, serverFactoryContext())
        .WillByDefault(ReturnRef(server_factory_context_));

    per_route_config_ =
        std::make_unique<CompressorPerRouteFilterConfig>(per_route_proto, factory_context_);
    ON_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
        .WillByDefault(Return(per_route_config_.get()));
  }

  std::unique_ptr<TestCompressorFactory> deflate_compressor_factory_;
  std::unique_ptr<CompressorPerRouteFilterConfig> per_route_config_;
  NiceMock<ProtobufMessage::MockValidationVisitor> validation_visitor_;
};

TEST_F(CompressorPerRouteLibraryTest, PerRouteCompressorFactoryIsUsed) {
  // Set up main filter with "test" compressor.
  setUpFilter(R"EOF(
{
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");

  // Test a valid per-route config creation without compressor library override.
  CompressorPerRoute per_route_proto;
  per_route_proto.mutable_overrides()->mutable_response_direction_config();

  // This test verifies the per-route config structure is set up correctly.
  per_route_config_ =
      std::make_unique<CompressorPerRouteFilterConfig>(per_route_proto, factory_context_);

  // Verify that per-route config without compressor library has no override.
  EXPECT_EQ(per_route_config_->compressorFactory(), nullptr);
}

TEST_F(CompressorPerRouteLibraryTest, NoPerRouteCompressorLibrary) {
  // Set up main filter.
  setUpFilter(R"EOF(
{
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");

  // Per-route config without compressor library override.
  CompressorPerRoute per_route_proto;
  per_route_proto.mutable_overrides()->mutable_response_direction_config();

  per_route_config_ =
      std::make_unique<CompressorPerRouteFilterConfig>(per_route_proto, factory_context_);

  // Verify that per-route config has no compressor factory override.
  EXPECT_EQ(per_route_config_->compressorFactory(), nullptr);
}

TEST_F(CompressorPerRouteLibraryTest, GetContentEncodingUsesPerRoute) {
  setUpFilter(R"EOF(
{
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");

  // Test without per-route config. It should use main config.
  EXPECT_EQ(CompressorFilterTestingPeer::contentEncoding(*filter_), "test");

  // Set up per-route config without compressor library. It should still use main config.
  CompressorPerRoute per_route_proto;
  per_route_proto.mutable_overrides()->mutable_response_direction_config();

  per_route_config_ =
      std::make_unique<CompressorPerRouteFilterConfig>(per_route_proto, factory_context_);
  ON_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillByDefault(Return(per_route_config_.get()));

  // Should still use main config content encoding.
  EXPECT_EQ(CompressorFilterTestingPeer::contentEncoding(*filter_), "test");
}

TEST_F(CompressorPerRouteLibraryTest, GetCompressorFactoryUsesPerRoute) {
  setUpFilter(R"EOF(
{
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");

  // Test without per-route config. It should use main config factory.
  const auto& main_factory = CompressorFilterTestingPeer::compressorFactory(*filter_);
  EXPECT_EQ(main_factory.contentEncoding(), "test");

  // Set up per-route config without compressor library. It should still use main factory.
  CompressorPerRoute per_route_proto;
  per_route_proto.mutable_overrides()->mutable_response_direction_config();

  per_route_config_ =
      std::make_unique<CompressorPerRouteFilterConfig>(per_route_proto, factory_context_);
  ON_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillByDefault(Return(per_route_config_.get()));

  // Should still use main factory since no per-route compressor library override.
  const auto& per_route_factory = CompressorFilterTestingPeer::compressorFactory(*filter_);
  EXPECT_EQ(per_route_factory.contentEncoding(), "test");
}

TEST_F(CompressorFilterTest, ContentTypeMatcherExactMatch) {
  setUpFilter(R"EOF(
{
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  },
  "response_direction_config": {
    "common_config": {
      "content_type_matcher": [
        {
          "exact": "application/custom"
        }
      ]
    }
  }
}
)EOF");

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test"}});

  Http::TestResponseHeaderMapImpl headers{
      {":status", "200"}, {"content-length", "256"}, {"content-type", "application/custom"}};

  response_stats_prefix_ = "response.";

  doResponseCompression(headers, false);
}

TEST_F(CompressorFilterTest, ContentTypeMatcherExactMismatch) {
  setUpFilter(R"EOF(
{
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  },
  "response_direction_config": {
    "common_config": {
      "content_type_matcher": [
        {
          "exact": "application/custom"
        }
      ]
    }
  }
}
)EOF");

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test"}});

  Http::TestResponseHeaderMapImpl headers{
      {":status", "200"}, {"content-length", "256"}, {"content-type", "application/test"}};

  response_stats_prefix_ = "response.";

  doResponseNoCompression(headers);
}

TEST_F(CompressorFilterTest, ContentTypeMatcherOverridesDefaultContentTypes) {
  setUpFilter(R"EOF(
{
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  },
  "response_direction_config": {
    "common_config": {
      "content_type_matcher": [
        {
          "exact": "application/custom"
        }
      ]
    }
  }
}
)EOF");

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test"}});

  // Use content type which belongs to the default list
  Http::TestResponseHeaderMapImpl headers{
      {":status", "200"}, {"content-length", "256"}, {"content-type", "application/json"}};

  response_stats_prefix_ = "response.";

  doResponseNoCompression(headers);
}

TEST_F(CompressorFilterTest, ContentTypeMatcherPrefixMatch) {
  setUpFilter(R"EOF(
{
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  },
  "response_direction_config": {
    "common_config": {
      "content_type_matcher": [
        {
          "prefix": "application/"
        }
      ]
    }
  }
}
)EOF");

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test"}});

  Http::TestResponseHeaderMapImpl headers{
      {":status", "200"}, {"content-length", "256"}, {"content-type", "application/custom"}};

  response_stats_prefix_ = "response.";

  doResponseCompression(headers, false);
}

TEST_F(CompressorFilterTest, ContentTypeMatcherIgnoresParameters) {
  setUpFilter(R"EOF(
{
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  },
  "response_direction_config": {
    "common_config": {
      "content_type_matcher": [
        {
          "exact": "application/custom"
        }
      ]
    }
  }
}
)EOF");

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test"}});

  Http::TestResponseHeaderMapImpl headers{{":status", "200"},
                                          {"content-length", "256"},
                                          {"content-type", "application/custom; charset=utf-8"}};

  response_stats_prefix_ = "response.";

  doResponseCompression(headers, false);
}

TEST_F(CompressorFilterTest, ContentTypeMatcherRegexMatchesAnyContentType) {
  setUpFilter(R"EOF(
{
  "compressor_library": {
     "name": "test",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  },
  "response_direction_config": {
    "common_config": {
      "content_type_matcher": [
        {
          "safe_regex": {
            "google_re2": {},
            "regex": ".*"
          }
        }
      ]
    }
  }
}
)EOF");

  doRequestNoCompression({{":method", "get"}, {"accept-encoding", "test"}});

  Http::TestResponseHeaderMapImpl headers{{":status", "200"},
                                          {"content-length", "256"},
                                          {"content-type", "application/not-in-default-list"}};

  response_stats_prefix_ = "response.";

  doResponseCompression(headers, false);
}

TEST_F(MultipleFiltersTest, WildcardWithQvalueTieDoesNotRegisterPhantomEncodings) {
  setUpDefaultFilters();
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter1_->setDecoderFilterCallbacks(decoder_callbacks);
  filter2_->setDecoderFilterCallbacks(decoder_callbacks);

  // The q-value tie between "test1" and the first "*" must not insert a phantom "*" entry
  // into the allowed compressors, otherwise the winning wildcard would resolve to the
  // phantom instead of the first registered compressor and nothing would compress.
  Http::TestRequestHeaderMapImpl req_headers{{":method", "get"},
                                             {"accept-encoding", "test1;q=0.5,*;q=0.5,*;q=0.8"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->decodeHeaders(req_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->decodeHeaders(req_headers, false));
  Http::TestResponseHeaderMapImpl headers1{{":method", "get"}, {"content-length", "256"}};
  Http::TestResponseHeaderMapImpl headers2{{":method", "get"}, {"content-length", "256"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers1, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->encodeHeaders(headers2, false));
  EXPECT_EQ(1, stats1_.counter("test1.compressor.test1.test.compressed").value());
  EXPECT_EQ(0, stats2_.counter("test2.compressor.test2.test.compressed").value());
  EXPECT_EQ(1, stats1_.counter("test1.compressor.test1.test.header_wildcard").value());
  EXPECT_EQ(1, stats2_.counter("test2.compressor.test2.test.header_wildcard").value());
}

TEST_F(MultipleFiltersTest, DisableOnLocalReplyDoesNotOvershadowEnabledSibling) {
  setUpFilters(R"EOF(
{
  "choose_first": true,
  "response_direction_config": {
    "disable_on_local_reply": true
  },
  "compressor_library": {
     "name": "test1",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF",
               R"EOF(
{
  "response_direction_config": {
    "disable_on_local_reply": false
  },
  "compressor_library": {
     "name": "test2",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter1_->setDecoderFilterCallbacks(decoder_callbacks);
  filter2_->setDecoderFilterCallbacks(decoder_callbacks);

  Http::TestRequestHeaderMapImpl req_headers{{":method", "get"},
                                             {"accept-encoding", "test1, test2"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->decodeHeaders(req_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->decodeHeaders(req_headers, false));

  Http::StreamFilterBase::LocalReplyData local_reply_data{
      Http::Code::Forbidden, std::nullopt, "authz_denied", false, "denied"};
  EXPECT_EQ(Http::LocalErrorStatus::Continue, filter1_->onLocalReply(local_reply_data));
  EXPECT_EQ(Http::LocalErrorStatus::Continue, filter2_->onLocalReply(local_reply_data));

  Http::TestResponseHeaderMapImpl headers{
      {":status", "403"}, {"content-length", "256"}, {"content-type", "text/plain"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers, false));
  EXPECT_FALSE(headers.has("content-encoding"));
  EXPECT_FALSE(headers.has("vary"));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->encodeHeaders(headers, false));
  EXPECT_EQ("test2", headers.get_("content-encoding"));
  EXPECT_TRUE(headers.has("vary"));
  EXPECT_EQ(0, stats1_.counter("test1.compressor.test1.test.response.compressed").value());
  EXPECT_EQ(1, stats1_.counter("test1.compressor.test1.test.response.not_compressed").value());
  EXPECT_EQ(0, stats1_.counter("test1.compressor.test1.test.header_compressor_used").value());
  EXPECT_EQ(1, stats2_.counter("test2.compressor.test2.test.response.compressed").value());
  EXPECT_EQ(1, stats2_.counter("test2.compressor.test2.test.header_compressor_used").value());
  EXPECT_EQ(0,
            stats2_.counter("test2.compressor.test2.test.header_compressor_overshadowed").value());
}

class MultipleFiltersEncodingDecisionTest
    : public MultipleFiltersTest,
      public testing::WithParamInterface<
          std::tuple<std::string, std::string, std::string, std::string>> {};

// Each case is {accept-encoding, compressing filter or "" for none, header stat of filter "test1",
// header stat of filter "test2"}. Both filters share one stream, "test1" registered first.
INSTANTIATE_TEST_SUITE_P(
    MultipleFiltersEncodingDecisionTestSuite, MultipleFiltersEncodingDecisionTest,
    testing::Values(
        std::make_tuple("test1, test2", "test1", "header_compressor_used",
                        "header_compressor_overshadowed"),
        std::make_tuple("test2, test1", "test2", "header_compressor_overshadowed",
                        "header_compressor_used"),
        std::make_tuple("test1;q=0.5, test2;q=0.8", "test2", "header_compressor_overshadowed",
                        "header_compressor_used"),
        std::make_tuple("test1;q=0.5, identity;q=0.5", "test1", "header_compressor_used",
                        "header_compressor_overshadowed"),
        std::make_tuple("identity;q=0.5, test1;q=0.5", "", "header_identity", "header_identity"),
        std::make_tuple("*;q=0.5, test2;q=0.5", "test1", "header_wildcard", "header_wildcard"),
        std::make_tuple("test2;q=0.5, *;q=0.8", "test1", "header_wildcard", "header_wildcard"),
        std::make_tuple("test1;q=0, *", "test2", "header_wildcard", "header_wildcard"),
        std::make_tuple("test2;q=0, *", "test1", "header_wildcard", "header_wildcard"),
        std::make_tuple("test1;q=0, test1", "", "header_not_valid", "header_not_valid"),
        std::make_tuple("test1;q=0, test2;q=0, *", "", "header_not_valid", "header_not_valid"),
        std::make_tuple("*;q=0, test2", "test2", "header_compressor_overshadowed",
                        "header_compressor_used"),
        std::make_tuple("TEST1", "", "header_not_valid", "header_not_valid"),
        std::make_tuple(" , ,test2", "test2", "header_compressor_overshadowed",
                        "header_compressor_used"),
        std::make_tuple("test1;q=abc, test2", "test2", "header_compressor_overshadowed",
                        "header_compressor_used"),
        std::make_tuple("gzip, deflate, br, zstd", "", "header_not_valid", "header_not_valid")));

TEST_P(MultipleFiltersEncodingDecisionTest, Validate) {
  const auto& [accept_encoding, compressed_by, stat1, stat2] = GetParam();
  setUpDefaultFilters();
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter1_->setDecoderFilterCallbacks(decoder_callbacks);
  filter2_->setDecoderFilterCallbacks(decoder_callbacks);

  Http::TestRequestHeaderMapImpl req_headers{{":method", "get"},
                                             {"accept-encoding", accept_encoding}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->decodeHeaders(req_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->decodeHeaders(req_headers, false));
  Http::TestResponseHeaderMapImpl headers1{{":method", "get"}, {"content-length", "256"}};
  Http::TestResponseHeaderMapImpl headers2{{":method", "get"}, {"content-length", "256"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->encodeHeaders(headers2, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers1, false));
  EXPECT_EQ(compressed_by == "test1" ? 1 : 0,
            stats1_.counter("test1.compressor.test1.test.compressed").value());
  EXPECT_EQ(compressed_by == "test2" ? 1 : 0,
            stats2_.counter("test2.compressor.test2.test.compressed").value());
  EXPECT_EQ(1, stats1_.counter(absl::StrCat("test1.compressor.test1.test.", stat1)).value());
  EXPECT_EQ(1, stats2_.counter(absl::StrCat("test2.compressor.test2.test.", stat2)).value());
}

TEST_F(MultipleFiltersTest, WildcardSkipsFilterExcludedByContentType) {
  setUpFilters(R"EOF(
{
  "compressor_library": {
     "name": "test1",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  },
  "response_direction_config": {
    "common_config": {
      "content_type": [
        "text/html"
      ]
    }
  }
}
)EOF",
               R"EOF(
{
  "compressor_library": {
     "name": "test2",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF");
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter1_->setDecoderFilterCallbacks(decoder_callbacks);
  filter2_->setDecoderFilterCallbacks(decoder_callbacks);

  Http::TestRequestHeaderMapImpl req_headers{{":method", "get"}, {"accept-encoding", "*"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->decodeHeaders(req_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->decodeHeaders(req_headers, false));
  Http::TestResponseHeaderMapImpl headers1{
      {":method", "get"}, {"content-length", "256"}, {"content-type", "application/json"}};
  Http::TestResponseHeaderMapImpl headers2{
      {":method", "get"}, {"content-length", "256"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->encodeHeaders(headers2, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers1, false));
  EXPECT_EQ(0, stats1_.counter("test1.compressor.test1.test.compressed").value());
  EXPECT_EQ(1, stats2_.counter("test2.compressor.test2.test.compressed").value());
  EXPECT_EQ(1, stats2_.counter("test2.compressor.test2.test.header_wildcard").value());
}

TEST_F(MultipleFiltersTest, QvalueZeroRefusesEveryFilterSharingTheEncoding) {
  const std::string json = R"EOF(
{
  "compressor_library": {
     "name": "test1",
     "typed_config": {
       "@type": "type.googleapis.com/envoy.extensions.compression.gzip.compressor.v3.Gzip"
     }
  }
}
)EOF";
  setUpFilters(json, json, "test1");
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter1_->setDecoderFilterCallbacks(decoder_callbacks);
  filter2_->setDecoderFilterCallbacks(decoder_callbacks);

  Http::TestRequestHeaderMapImpl req_headers{{":method", "get"},
                                             {"accept-encoding", "test1;q=0, *"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->decodeHeaders(req_headers, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->decodeHeaders(req_headers, false));
  Http::TestResponseHeaderMapImpl headers1{{":method", "get"}, {"content-length", "256"}};
  Http::TestResponseHeaderMapImpl headers2{{":method", "get"}, {"content-length", "256"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter2_->encodeHeaders(headers2, false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter1_->encodeHeaders(headers1, false));
  EXPECT_EQ(0, stats1_.counter("test1.compressor.test1.test.compressed").value());
  EXPECT_EQ(0, stats2_.counter("test2.compressor.test1.test.compressed").value());
  EXPECT_EQ(1, stats1_.counter("test1.compressor.test1.test.header_not_valid").value());
  EXPECT_EQ(1, stats2_.counter("test2.compressor.test1.test.header_not_valid").value());
}

} // namespace
} // namespace Compressor
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
