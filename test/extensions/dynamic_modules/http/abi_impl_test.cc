#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include "envoy/common/logger.h"
#include "envoy/extensions/transport_sockets/tls/v3/secret.pb.h"
#include "envoy/registry/registry.h"

#include "source/common/memory/stats.h"
#include "source/common/network/address_impl.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/stats/allocator.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/common/stats/thread_local_store.h"
#include "source/common/thread_local/thread_local_impl.h"
#include "source/extensions/dynamic_modules/abi_context_accessors.h"
#include "source/extensions/filters/http/dynamic_modules/filter.h"
#include "source/extensions/filters/http/dynamic_modules/filter_config.h"

#include "test/common/memory/memory_test_utility.h"
#include "test/common/stats/stat_test_utility.h"
#include "test/extensions/dynamic_modules/util.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/router/mocks.h"
#include "test/mocks/server/overload_manager.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/ssl/mocks.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/mocks/tracing/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/mocks/upstream/host_set.h"
#include "test/mocks/upstream/priority_set.h"
#include "test/mocks/upstream/thread_local_cluster.h"
#include "test/test_common/logging.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/struct_matchers.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_map.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "gmock/gmock.h"

using testing::_;
using testing::Contains;
using testing::Eq;
using testing::Key;
using testing::NotNull;
using testing::UnorderedElementsAre;

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace HttpFilters {

namespace {

// Test ObjectFactory that creates a StringAccessorImpl from bytes. Used to test the typed filter
// state ABI callbacks.
class HttpTestTypedObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return "envoy.test.http_typed_object"; }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view data) const override {
    if (data == "BAD_VALUE") {
      return nullptr;
    }
    return std::make_unique<Router::StringAccessorImpl>(data);
  }
};

REGISTER_FACTORY(HttpTestTypedObjectFactory, StreamInfo::FilterState::ObjectFactory);

// A second typed object factory under a distinct name, so a test can store two filter-state values
// and verify that consecutive getter calls do not invalidate each other.
class HttpSecondTestTypedObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return "envoy.test.http_typed_object_second"; }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view data) const override {
    return std::make_unique<Router::StringAccessorImpl>(data);
  }
};

REGISTER_FACTORY(HttpSecondTestTypedObjectFactory, StreamInfo::FilterState::ObjectFactory);

// A filter state object that does not support serialization. This is used to test the
// `get_filter_state_typed` fallback when `serializeAsString()` returns nullopt.
class HttpNonSerializableObject : public StreamInfo::FilterState::Object {};

class HttpNonSerializableObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return "envoy.test.http_non_serializable_object"; }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view) const override {
    return std::make_unique<HttpNonSerializableObject>();
  }
};

REGISTER_FACTORY(HttpNonSerializableObjectFactory, StreamInfo::FilterState::ObjectFactory);

} // namespace

class DynamicModuleHttpFilterTest : public testing::Test {
public:
  void SetUp() override {
    filter_ = std::make_unique<DynamicModuleHttpFilter>(nullptr, symbol_table_, 3);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
  }

  Stats::SymbolTableImpl symbol_table_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  Http::TestRequestHeaderMapImpl request_headers_;
  Http::TestRequestTrailerMapImpl request_trailers_;
  Http::TestResponseHeaderMapImpl response_headers_;
  Http::TestResponseTrailerMapImpl response_trailers_;
  std::unique_ptr<DynamicModuleHttpFilter> filter_;
};

class DynamicModuleHttpFilterHeaderTest
    : public DynamicModuleHttpFilterTest,
      public ::testing::WithParamInterface<envoy_dynamic_module_type_http_header_type> {};

INSTANTIATE_TEST_SUITE_P(
    HeaderTest, DynamicModuleHttpFilterHeaderTest,
    ::testing::Values(envoy_dynamic_module_type_http_header_type_RequestHeader,
                      envoy_dynamic_module_type_http_header_type_RequestTrailer,
                      envoy_dynamic_module_type_http_header_type_ResponseHeader,
                      envoy_dynamic_module_type_http_header_type_ResponseTrailer));

TEST_P(DynamicModuleHttpFilterHeaderTest, GetHeaderValue) {
  envoy_dynamic_module_type_http_header_type header_type = GetParam();

  // Test with nullptr accessors.
  envoy_dynamic_module_type_envoy_buffer result_buffer{nullptr, 0};
  size_t index = 0;
  size_t optional_size = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_header(
      filter_.get(), header_type, {nullptr, 0}, &result_buffer, index, &optional_size));
  EXPECT_EQ(result_buffer.ptr, nullptr);
  EXPECT_EQ(result_buffer.length, 0);
  EXPECT_EQ(optional_size, 0);

  std::initializer_list<std::pair<std::string, std::string>> headers = {
      {"single", "value"}, {"multi", "value1"}, {"multi", "value2"}};
  Http::TestRequestHeaderMapImpl request_headers{headers};
  Http::TestRequestTrailerMapImpl request_trailers{headers};
  Http::TestResponseHeaderMapImpl response_headers{headers};
  Http::TestResponseTrailerMapImpl response_trailers{headers};
  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<RequestHeaderMap>(request_headers)));
  EXPECT_CALL(decoder_callbacks_, requestTrailers())
      .WillRepeatedly(testing::Return(makeOptRef<RequestTrailerMap>(request_trailers)));
  EXPECT_CALL(encoder_callbacks_, responseHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<ResponseHeaderMap>(response_headers)));
  EXPECT_CALL(encoder_callbacks_, responseTrailers())
      .WillRepeatedly(testing::Return(makeOptRef<ResponseTrailerMap>(response_trailers)));

  // The key is not found.
  std::string key = "nonexistent";
  result_buffer = {nullptr, 0};
  index = 0;
  optional_size = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_header(
      filter_.get(), header_type, {key.data(), key.size()}, &result_buffer, index, &optional_size));
  EXPECT_EQ(optional_size, 0);
  EXPECT_EQ(result_buffer.ptr, nullptr);
  EXPECT_EQ(result_buffer.length, 0);
  // The key is found for single value.
  key = "single";

  result_buffer = {nullptr, 0};
  index = 0;
  optional_size = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_header(
      filter_.get(), header_type, {key.data(), key.size()}, &result_buffer, index, &optional_size));
  EXPECT_EQ(optional_size, 1);
  EXPECT_NE(result_buffer.ptr, nullptr);
  EXPECT_EQ(result_buffer.length, 5);
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "value");
  // key is found for the single value but index is out of range.
  result_buffer = {nullptr, 0};
  index = 1;
  optional_size = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_header(
      filter_.get(), header_type, {key.data(), key.size()}, &result_buffer, index, &optional_size));
  EXPECT_EQ(optional_size, 1);
  EXPECT_EQ(result_buffer.ptr, nullptr);
  EXPECT_EQ(result_buffer.length, 0);

  // The key is found for multiple values.
  key = "multi";

  result_buffer = {nullptr, 0};
  index = 0;
  optional_size = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_header(
      filter_.get(), header_type, {key.data(), key.size()}, &result_buffer, index, &optional_size));
  EXPECT_EQ(optional_size, 2);
  EXPECT_NE(result_buffer.ptr, nullptr);
  EXPECT_EQ(result_buffer.length, 6);
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "value1");
  result_buffer = {nullptr, 0};
  index = 1;
  optional_size = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_header(
      filter_.get(), header_type, {key.data(), key.size()}, &result_buffer, index, &optional_size));
  EXPECT_EQ(optional_size, 2);
  EXPECT_NE(result_buffer.ptr, nullptr);
  EXPECT_EQ(result_buffer.length, 6);
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "value2");
  // The key is found for multiple values but index is out of range.
  result_buffer = {nullptr, 0};
  index = 2;
  optional_size = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_header(
      filter_.get(), header_type, {key.data(), key.size()}, &result_buffer, index, &optional_size));
  EXPECT_EQ(optional_size, 2);
  EXPECT_EQ(result_buffer.ptr, nullptr);
  EXPECT_EQ(result_buffer.length, 0);
}

TEST_P(DynamicModuleHttpFilterHeaderTest, GetHeaderValues) {
  envoy_dynamic_module_type_http_header_type header_type = GetParam();

  // The header map is not available.
  std::string key = "multi";
  envoy_dynamic_module_type_envoy_buffer result_buffers[2] = {{nullptr, 0}, {nullptr, 0}};
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_header_values(
      filter_.get(), header_type, {key.data(), key.size()}, result_buffers));

  std::initializer_list<std::pair<std::string, std::string>> headers = {
      {"single", "value"}, {"multi", "value1"}, {"multi", "value2"}};
  Http::TestRequestHeaderMapImpl request_headers{headers};
  Http::TestRequestTrailerMapImpl request_trailers{headers};
  Http::TestResponseHeaderMapImpl response_headers{headers};
  Http::TestResponseTrailerMapImpl response_trailers{headers};
  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<RequestHeaderMap>(request_headers)));
  EXPECT_CALL(decoder_callbacks_, requestTrailers())
      .WillRepeatedly(testing::Return(makeOptRef<RequestTrailerMap>(request_trailers)));
  EXPECT_CALL(encoder_callbacks_, responseHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<ResponseHeaderMap>(response_headers)));
  EXPECT_CALL(encoder_callbacks_, responseTrailers())
      .WillRepeatedly(testing::Return(makeOptRef<ResponseTrailerMap>(response_trailers)));

  // All values for a multi-value key are filled in a single call.
  result_buffers[0] = {nullptr, 0};
  result_buffers[1] = {nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_header_values(
      filter_.get(), header_type, {key.data(), key.size()}, result_buffers));
  EXPECT_EQ(std::string(result_buffers[0].ptr, result_buffers[0].length), "value1");
  EXPECT_EQ(std::string(result_buffers[1].ptr, result_buffers[1].length), "value2");

  // A single-value key fills exactly one entry.
  key = "single";
  result_buffers[0] = {nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_header_values(
      filter_.get(), header_type, {key.data(), key.size()}, result_buffers));
  EXPECT_EQ(std::string(result_buffers[0].ptr, result_buffers[0].length), "value");

  // A key with no values leaves the map present but fills nothing.
  key = "nonexistent";
  result_buffers[0] = {nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_header_values(
      filter_.get(), header_type, {key.data(), key.size()}, result_buffers));
  EXPECT_EQ(result_buffers[0].ptr, nullptr);
  EXPECT_EQ(result_buffers[0].length, 0);
}

TEST_P(DynamicModuleHttpFilterHeaderTest, AddHeaderValue) {
  envoy_dynamic_module_type_http_header_type header_type = GetParam();

  // Test with nullptr accessors.
  const std::string key = "key";
  const std::string value = "value";

  EXPECT_FALSE(envoy_dynamic_module_callback_http_add_header(
      filter_.get(), header_type, {key.data(), key.size()}, {value.data(), value.size()}));

  std::initializer_list<std::pair<std::string, std::string>> headers = {
      {"single", "value"}, {"multi", "value1"}, {"multi", "value2"}};
  Http::TestRequestHeaderMapImpl request_headers{headers};
  Http::TestRequestTrailerMapImpl request_trailers{headers};
  Http::TestResponseHeaderMapImpl response_headers{headers};
  Http::TestResponseTrailerMapImpl response_trailers{headers};
  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<RequestHeaderMap>(request_headers)));
  EXPECT_CALL(decoder_callbacks_, requestTrailers())
      .WillRepeatedly(testing::Return(makeOptRef<RequestTrailerMap>(request_trailers)));
  EXPECT_CALL(encoder_callbacks_, responseHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<ResponseHeaderMap>(response_headers)));
  EXPECT_CALL(encoder_callbacks_, responseTrailers())
      .WillRepeatedly(testing::Return(makeOptRef<ResponseTrailerMap>(response_trailers)));

  Http::HeaderMap* header_map = nullptr;
  if (header_type == envoy_dynamic_module_type_http_header_type_RequestHeader) {
    header_map = &request_headers;
  } else if (header_type == envoy_dynamic_module_type_http_header_type_RequestTrailer) {
    header_map = &request_trailers;
  } else if (header_type == envoy_dynamic_module_type_http_header_type_ResponseHeader) {
    header_map = &response_headers;
  } else if (header_type == envoy_dynamic_module_type_http_header_type_ResponseTrailer) {
    header_map = &response_trailers;
  } else {
    FAIL();
  }

  // Non existing key.
  const std::string new_key = "new_one";
  const std::string new_value = "value";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_add_header(filter_.get(), header_type,
                                                            {new_key.data(), new_key.size()},
                                                            {new_value.data(), new_value.size()}));

  auto values = header_map->get(Envoy::Http::LowerCaseString(new_key));
  EXPECT_EQ(values.size(), 1);
  EXPECT_EQ(values[0]->value().getStringView(), new_value);

  // Existing non-multi key.
  const std::string key2 = "single";
  const std::string value2 = "new_value";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_add_header(
      filter_.get(), header_type, {key2.data(), key2.size()}, {value2.data(), value2.size()}));

  auto values2 = header_map->get(Envoy::Http::LowerCaseString(key2));
  EXPECT_EQ(values2.size(), 2);
  EXPECT_EQ(values2[0]->value().getStringView(), "value");
  EXPECT_EQ(values2[1]->value().getStringView(), value2);

  // Existing multi key keeps its values and gains the new one.
  const std::string key3 = "multi";
  const std::string value3 = "new_value";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_add_header(
      filter_.get(), header_type, {key3.data(), key3.size()}, {value3.data(), value3.size()}));

  auto values3 = header_map->get(Envoy::Http::LowerCaseString(key3));
  EXPECT_EQ(values3.size(), 3);
  EXPECT_EQ(values3[0]->value().getStringView(), "value1");
  EXPECT_EQ(values3[1]->value().getStringView(), "value2");
  EXPECT_EQ(values3[2]->value().getStringView(), value3);
}

TEST_P(DynamicModuleHttpFilterHeaderTest, SetHeaderValue) {
  envoy_dynamic_module_type_http_header_type header_type = GetParam();

  // Test with nullptr accessors.
  const std::string key = "key";
  const std::string value = "value";
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_header(
      filter_.get(), header_type, {key.data(), key.size()}, {value.data(), value.size()}));

  std::initializer_list<std::pair<std::string, std::string>> headers = {
      {"single", "value"}, {"multi", "value1"}, {"multi", "value2"}};
  Http::TestRequestHeaderMapImpl request_headers{headers};
  Http::TestRequestTrailerMapImpl request_trailers{headers};
  Http::TestResponseHeaderMapImpl response_headers{headers};
  Http::TestResponseTrailerMapImpl response_trailers{headers};
  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<RequestHeaderMap>(request_headers)));
  EXPECT_CALL(decoder_callbacks_, requestTrailers())
      .WillRepeatedly(testing::Return(makeOptRef<RequestTrailerMap>(request_trailers)));
  EXPECT_CALL(encoder_callbacks_, responseHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<ResponseHeaderMap>(response_headers)));
  EXPECT_CALL(encoder_callbacks_, responseTrailers())
      .WillRepeatedly(testing::Return(makeOptRef<ResponseTrailerMap>(response_trailers)));

  Http::HeaderMap* header_map = nullptr;
  if (header_type == envoy_dynamic_module_type_http_header_type_RequestHeader) {
    header_map = &request_headers;
  } else if (header_type == envoy_dynamic_module_type_http_header_type_RequestTrailer) {
    header_map = &request_trailers;
  } else if (header_type == envoy_dynamic_module_type_http_header_type_ResponseHeader) {
    header_map = &response_headers;
  } else if (header_type == envoy_dynamic_module_type_http_header_type_ResponseTrailer) {
    header_map = &response_trailers;
  } else {
    FAIL();
  }

  // Non existing key.
  const std::string new_key = "new_one";
  const std::string new_value = "value";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_header(filter_.get(), header_type,
                                                            {new_key.data(), new_key.size()},
                                                            {new_value.data(), new_value.size()}));

  auto values = header_map->get(Envoy::Http::LowerCaseString(new_key));
  EXPECT_EQ(values.size(), 1);
  EXPECT_EQ(values[0]->value().getStringView(), new_value);

  // Existing non-multi key.
  const std::string key2 = "single";
  const std::string value2 = "new_value";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_header(
      filter_.get(), header_type, {key2.data(), key2.size()}, {value2.data(), value2.size()}));

  auto values2 = header_map->get(Envoy::Http::LowerCaseString(key2));
  EXPECT_EQ(values2.size(), 1);
  EXPECT_EQ(values2[0]->value().getStringView(), value2);

  // Existing multi key must be replaced by a single value.
  const std::string key3 = "multi";
  const std::string value3 = "new_value";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_header(
      filter_.get(), header_type, {key3.data(), key3.size()}, {value3.data(), value3.size()}));

  auto values3 = header_map->get(Envoy::Http::LowerCaseString(key3));
  EXPECT_EQ(values3.size(), 1);
  EXPECT_EQ(values3[0]->value().getStringView(), value3);

  // Remove the key by passing null value.
  const std::string remove_key = "single";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_header(
      filter_.get(), header_type, {remove_key.data(), remove_key.size()}, {nullptr, 0}));
  auto removed_values = header_map->get(Envoy::Http::LowerCaseString(remove_key));
  EXPECT_EQ(removed_values.size(), 0);

  // An empty value removes the key too.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_header(
      filter_.get(), header_type, {key3.data(), key3.size()}, {value3.data(), 0}));
  EXPECT_EQ(header_map->get(Envoy::Http::LowerCaseString(key3)).size(), 0);
}

TEST_P(DynamicModuleHttpFilterHeaderTest, GetHeadersCount) {
  envoy_dynamic_module_type_http_header_type header_type = GetParam();

  // Test with nullptr accessors.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_headers_size(filter_.get(), header_type), 0);

  std::initializer_list<std::pair<std::string, std::string>> headers = {
      {"single", "value"}, {"multi", "value1"}, {"multi", "value2"}};
  Http::TestRequestHeaderMapImpl request_headers{headers};
  Http::TestRequestTrailerMapImpl request_trailers{headers};
  Http::TestResponseHeaderMapImpl response_headers{headers};
  Http::TestResponseTrailerMapImpl response_trailers{headers};
  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<RequestHeaderMap>(request_headers)));
  EXPECT_CALL(decoder_callbacks_, requestTrailers())
      .WillRepeatedly(testing::Return(makeOptRef<RequestTrailerMap>(request_trailers)));
  EXPECT_CALL(encoder_callbacks_, responseHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<ResponseHeaderMap>(response_headers)));
  EXPECT_CALL(encoder_callbacks_, responseTrailers())
      .WillRepeatedly(testing::Return(makeOptRef<ResponseTrailerMap>(response_trailers)));

  EXPECT_EQ(envoy_dynamic_module_callback_http_get_headers_size(filter_.get(), header_type), 3);
}

TEST_P(DynamicModuleHttpFilterHeaderTest, GetHeaders) {
  envoy_dynamic_module_type_http_header_type header_type = GetParam();

  // Test with nullptr accessors.
  envoy_dynamic_module_type_envoy_http_header result_headers[3];
  EXPECT_FALSE(
      envoy_dynamic_module_callback_http_get_headers(filter_.get(), header_type, result_headers));
  std::initializer_list<std::pair<std::string, std::string>> headers = {
      {"single", "value"}, {"multi", "value1"}, {"multi", "value2"}};
  Http::TestRequestHeaderMapImpl request_headers{headers};
  EXPECT_CALL(decoder_callbacks_, requestHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<RequestHeaderMap>(request_headers)));
  Http::TestRequestTrailerMapImpl request_trailers{headers};
  EXPECT_CALL(decoder_callbacks_, requestTrailers())
      .WillRepeatedly(testing::Return(makeOptRef<RequestTrailerMap>(request_trailers)));
  Http::TestResponseHeaderMapImpl response_headers{headers};
  EXPECT_CALL(encoder_callbacks_, responseHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<ResponseHeaderMap>(response_headers)));
  Http::TestResponseTrailerMapImpl response_trailers{headers};
  EXPECT_CALL(encoder_callbacks_, responseTrailers())
      .WillRepeatedly(testing::Return(makeOptRef<ResponseTrailerMap>(response_trailers)));

  EXPECT_TRUE(
      envoy_dynamic_module_callback_http_get_headers(filter_.get(), header_type, result_headers));

  EXPECT_EQ(result_headers[0].key_length, 6);
  EXPECT_EQ(std::string(result_headers[0].key_ptr, result_headers[0].key_length), "single");
  EXPECT_EQ(result_headers[0].value_length, 5);
  EXPECT_EQ(std::string(result_headers[0].value_ptr, result_headers[0].value_length), "value");

  EXPECT_EQ(result_headers[1].key_length, 5);
  EXPECT_EQ(std::string(result_headers[1].key_ptr, result_headers[1].key_length), "multi");
  EXPECT_EQ(result_headers[1].value_length, 6);
  EXPECT_EQ(std::string(result_headers[1].value_ptr, result_headers[1].value_length), "value1");

  EXPECT_EQ(result_headers[2].key_length, 5);
  EXPECT_EQ(std::string(result_headers[2].key_ptr, result_headers[2].key_length), "multi");
  EXPECT_EQ(result_headers[2].value_length, 6);
  EXPECT_EQ(std::string(result_headers[2].value_ptr, result_headers[2].value_length), "value2");
}

TEST_F(DynamicModuleHttpFilterTest, SendResponseNullptr) {
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Envoy::Http::Code::OK, Eq(""), _, Eq(0), Eq("dynamic_module")));
  envoy_dynamic_module_callback_http_send_response(filter_.get(), 200, nullptr, 0, {nullptr, 0},
                                                   {nullptr, 0});
}

TEST_F(DynamicModuleHttpFilterTest, SendResponseEmptyResponse) {
  Http::TestResponseHeaderMapImpl response_headers;
  EXPECT_CALL(encoder_callbacks_, responseHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<ResponseHeaderMap>(response_headers)));

  // Test with empty response.
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Envoy::Http::Code::OK, Eq(""), _, Eq(0), Eq("dynamic_module")));
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, _));

  envoy_dynamic_module_callback_http_send_response(filter_.get(), 200, nullptr, 0, {nullptr, 0},
                                                   {nullptr, 0});
}

TEST_F(DynamicModuleHttpFilterTest, SendResponse) {
  std::list<std::pair<std::string, std::string>> headers = {
      {"single", "value"}, {"multi", "value1"}, {"multi", "value2"}};
  size_t header_count = headers.size();
  auto header_array =
      std::make_unique<envoy_dynamic_module_type_module_http_header[]>(header_count);

  size_t index = 0;
  for (const auto& [key, value] : headers) {
    header_array[index].key_length = key.size();
    header_array[index].key_ptr = const_cast<char*>(key.c_str());
    header_array[index].value_length = value.size();
    header_array[index].value_ptr = const_cast<char*>(value.c_str());
    ++index;
  }
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Envoy::Http::Code::OK, Eq(""), _, Eq(0), Eq("dynamic_module")));
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, _)).WillOnce([](auto& headers, auto) {
    EXPECT_EQ(headers.get(Http::LowerCaseString("single"))[0]->value().getStringView(), "value");
    EXPECT_EQ(headers.get(Http::LowerCaseString("multi"))[0]->value().getStringView(), "value1");
    EXPECT_EQ(headers.get(Http::LowerCaseString("multi"))[1]->value().getStringView(), "value2");
  });

  envoy_dynamic_module_callback_http_send_response(filter_.get(), 200, header_array.get(),
                                                   header_count, {nullptr, 0}, {nullptr, 0});
}

TEST_F(DynamicModuleHttpFilterTest, SendResponseWithBody) {
  std::list<std::pair<std::string, std::string>> headers = {
      {"single", "value"}, {"multi", "value1"}, {"multi", "value2"}};
  size_t header_count = headers.size();
  auto header_array =
      std::make_unique<envoy_dynamic_module_type_module_http_header[]>(header_count);

  size_t index = 0;
  for (const auto& [key, value] : headers) {
    header_array[index].key_length = key.size();
    header_array[index].key_ptr = const_cast<char*>(key.c_str());
    header_array[index].value_length = value.size();
    header_array[index].value_ptr = const_cast<char*>(value.c_str());
    ++index;
  }

  const std::string body_str = "body";
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Envoy::Http::Code::OK, Eq("body"), _, Eq(0), Eq("dynamic_module")));
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, _)).WillOnce([](auto& headers, auto) {
    EXPECT_EQ(headers.get(Http::LowerCaseString("single"))[0]->value().getStringView(), "value");
    EXPECT_EQ(headers.get(Http::LowerCaseString("multi"))[0]->value().getStringView(), "value1");
    EXPECT_EQ(headers.get(Http::LowerCaseString("multi"))[1]->value().getStringView(), "value2");
  });
  envoy_dynamic_module_callback_http_send_response(
      filter_.get(), 200, header_array.get(), 3, {body_str.data(), body_str.size()}, {nullptr, 0});
}

TEST_F(DynamicModuleHttpFilterTest, SendResponseWithCustomResponseCodeDetails) {
  const std::string body_str = "body";
  absl::string_view test_details = "test_details";
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Envoy::Http::Code::OK, Eq("body"), _, Eq(0), Eq("test_details")));
  envoy_dynamic_module_callback_http_send_response(filter_.get(), 200, nullptr, 0,
                                                   {body_str.data(), body_str.size()},
                                                   {test_details.data(), test_details.size()});
}

// A non-200 reply leaves the gRPC status unset, so a gRPC client gets the mapped status
// (403 -> PERMISSION_DENIED) rather than OK.
TEST_F(DynamicModuleHttpFilterTest, SendResponseNon200LeavesGrpcStatusUnset) {
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Envoy::Http::Code::Forbidden, Eq(""), _,
                                                 Eq(std::nullopt), Eq("dynamic_module")));
  envoy_dynamic_module_callback_http_send_response(filter_.get(), 403, nullptr, 0, {nullptr, 0},
                                                   {nullptr, 0});
}

// The streaming-response ABI forwards to the encoder and sets sent_local_reply_. Each test pins the
// forwarded encoder call, then drives the matching encode hook and asserts it returns Continue
// without touching the null fixture config, which both proves the suppression and would crash
// before the fix.
TEST_F(DynamicModuleHttpFilterTest, SendResponseHeadersSuppressesEncodeHook) {
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, false));
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":status", .key_length = 7, .value_ptr = "200", .value_length = 3}};
  envoy_dynamic_module_callback_http_send_response_headers(filter_.get(), headers.data(),
                                                           headers.size(), false);
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(response_headers_, false));
}

TEST_F(DynamicModuleHttpFilterTest, SendResponseDataSuppressesEncodeHook) {
  EXPECT_CALL(decoder_callbacks_, encodeData(_, true));
  absl::string_view data = "chunk";
  envoy_dynamic_module_callback_http_send_response_data(filter_.get(), {data.data(), data.size()},
                                                        true);
  Buffer::OwnedImpl buffer("more");
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(buffer, false));
}

TEST_F(DynamicModuleHttpFilterTest, SendResponseTrailersSuppressesEncodeHook) {
  EXPECT_CALL(decoder_callbacks_, encodeTrailers_(_));
  std::vector<envoy_dynamic_module_type_module_http_header> trailers = {
      {.key_ptr = "x-trailer", .key_length = 9, .value_ptr = "v", .value_length = 1}};
  envoy_dynamic_module_callback_http_send_response_trailers(filter_.get(), trailers.data(),
                                                            trailers.size());
  EXPECT_EQ(Envoy::Http::FilterTrailersStatus::Continue,
            filter_->encodeTrailers(response_trailers_));
}

TEST_F(DynamicModuleHttpFilterTest, AddCustomFlag) {
  // Test with empty response.
  EXPECT_CALL(decoder_callbacks_.stream_info_, addCustomFlag(Eq("XXX")));
  absl::string_view flag = "XXX";
  envoy_dynamic_module_callback_http_add_custom_flag(filter_.get(), {flag.data(), flag.size()});
}

TEST_F(DynamicModuleHttpFilterTest, AddCustomFlagWithoutCallbacksNoop) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  absl::string_view flag = "XXX";
  envoy_dynamic_module_callback_http_add_custom_flag(&filter, {flag.data(), flag.size()});
}

// =============================================================================
// Tests for HTTP filter socket options.
// =============================================================================

TEST_F(DynamicModuleHttpFilterTest, SetAndGetSocketOptionInt) {
  const int64_t level = 1;
  const int64_t name = 2;
  const int64_t value = 12345;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_socket_option_int(
      filter_.get(), level, name, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Upstream, value));

  int64_t result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_socket_option_int(
      filter_.get(), level, name, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Upstream, &result));
  EXPECT_EQ(value, result);
}

// A level, name, or value outside the int range is rejected rather than truncated into a different
// option that would then be applied while reporting success.
TEST_F(DynamicModuleHttpFilterTest, SetSocketOptionRejectsOutOfRange) {
  const int64_t too_large = static_cast<int64_t>(std::numeric_limits<int>::max()) + 1;
  const int64_t too_small = static_cast<int64_t>(std::numeric_limits<int>::min()) - 1;
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_socket_option_int(
      filter_.get(), too_large, 2, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Upstream, 123));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_socket_option_int(
      filter_.get(), 1, too_small, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Upstream, 123));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_socket_option_int(
      filter_.get(), 1, 2, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Upstream, too_large));

  const std::string bytes = "x";
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_socket_option_bytes(
      filter_.get(), too_large, 2, envoy_dynamic_module_type_socket_option_state_Bound,
      envoy_dynamic_module_type_socket_direction_Upstream, {bytes.data(), bytes.size()}));
}

TEST_F(DynamicModuleHttpFilterTest, SetAndGetSocketOptionBytes) {
  const int64_t level = 3;
  const int64_t name = 4;
  const std::string value = "socket-bytes";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_socket_option_bytes(
      filter_.get(), level, name, envoy_dynamic_module_type_socket_option_state_Bound,
      envoy_dynamic_module_type_socket_direction_Upstream, {value.data(), value.size()}));

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_socket_option_bytes(
      filter_.get(), level, name, envoy_dynamic_module_type_socket_option_state_Bound,
      envoy_dynamic_module_type_socket_direction_Upstream, &result));
  EXPECT_EQ(value, std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleHttpFilterTest, GetSocketOptionIntMissing) {
  int64_t value = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_socket_option_int(
      filter_.get(), 99, 100, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Upstream, &value));
}

TEST_F(DynamicModuleHttpFilterTest, GetSocketOptionBytesMissing) {
  envoy_dynamic_module_type_envoy_buffer value_out;
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_socket_option_bytes(
      filter_.get(), 99, 100, envoy_dynamic_module_type_socket_option_state_Bound,
      envoy_dynamic_module_type_socket_direction_Upstream, &value_out));
}

TEST_F(DynamicModuleHttpFilterTest, SocketOptionInvalidState) {
  // Test with invalid state value (cast an invalid value).
  // Invalid state triggers ASSERT failure.
  const auto invalid_state = static_cast<envoy_dynamic_module_type_socket_option_state>(999);
  ASSERT_DEBUG_DEATH(envoy_dynamic_module_callback_http_set_socket_option_int(
                         filter_.get(), 1, 2, invalid_state,
                         envoy_dynamic_module_type_socket_direction_Upstream, 100),
                     "");

  int64_t result = 0;
  ASSERT_DEBUG_DEATH(envoy_dynamic_module_callback_http_get_socket_option_int(
                         filter_.get(), 1, 2, invalid_state,
                         envoy_dynamic_module_type_socket_direction_Upstream, &result),
                     "");
}

TEST_F(DynamicModuleHttpFilterTest, SocketOptionNullValueOut) {
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_socket_option_int(
      filter_.get(), 1, 2, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Upstream, nullptr));

  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_socket_option_bytes(
      filter_.get(), 1, 2, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Upstream, nullptr));
}

TEST_F(DynamicModuleHttpFilterTest, SetSocketOptionBytesNullPtr) {
  // Test with null pointer for bytes value.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_socket_option_bytes(
      filter_.get(), 1, 2, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Upstream, {nullptr, 0}));
}

TEST_F(DynamicModuleHttpFilterTest, SetSocketOptionIntNoCallbacks) {
  // Test with no decoder callbacks set.
  Stats::SymbolTableImpl symbol_table;
  auto filter_no_callbacks = std::make_unique<DynamicModuleHttpFilter>(nullptr, symbol_table, 3);
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_socket_option_int(
      filter_no_callbacks.get(), 1, 2, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Upstream, 100));
}

TEST_F(DynamicModuleHttpFilterTest, SetSocketOptionBytesNoCallbacks) {
  // Test with no decoder callbacks set.
  Stats::SymbolTableImpl symbol_table;
  auto filter_no_callbacks = std::make_unique<DynamicModuleHttpFilter>(nullptr, symbol_table, 3);
  const std::string value = "test-bytes";
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_socket_option_bytes(
      filter_no_callbacks.get(), 1, 2, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Upstream, {value.data(), value.size()}));
}

TEST_F(DynamicModuleHttpFilterTest, SocketOptionMultipleOptions) {
  // Add multiple options with different states.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_socket_option_int(
      filter_.get(), 1, 1, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Upstream, 100));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_socket_option_int(
      filter_.get(), 1, 1, envoy_dynamic_module_type_socket_option_state_Bound,
      envoy_dynamic_module_type_socket_direction_Upstream, 200));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_socket_option_int(
      filter_.get(), 1, 1, envoy_dynamic_module_type_socket_option_state_Listening,
      envoy_dynamic_module_type_socket_direction_Upstream, 300));
  const std::string bytes_val = "test-bytes";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_socket_option_bytes(
      filter_.get(), 2, 2, envoy_dynamic_module_type_socket_option_state_Listening,
      envoy_dynamic_module_type_socket_direction_Upstream, {bytes_val.data(), bytes_val.size()}));

  // Verify each option can be retrieved.
  int64_t int_result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_socket_option_int(
      filter_.get(), 1, 1, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Upstream, &int_result));
  EXPECT_EQ(100, int_result);

  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_socket_option_int(
      filter_.get(), 1, 1, envoy_dynamic_module_type_socket_option_state_Bound,
      envoy_dynamic_module_type_socket_direction_Upstream, &int_result));
  EXPECT_EQ(200, int_result);

  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_socket_option_int(
      filter_.get(), 1, 1, envoy_dynamic_module_type_socket_option_state_Listening,
      envoy_dynamic_module_type_socket_direction_Upstream, &int_result));
  EXPECT_EQ(300, int_result);

  envoy_dynamic_module_type_envoy_buffer bytes_result;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_socket_option_bytes(
      filter_.get(), 2, 2, envoy_dynamic_module_type_socket_option_state_Listening,
      envoy_dynamic_module_type_socket_direction_Upstream, &bytes_result));
  EXPECT_EQ(bytes_val, std::string(bytes_result.ptr, bytes_result.length));
}

// A module that sets the same option twice reads back the latest value, not the first one stored.
TEST_F(DynamicModuleHttpFilterTest, SocketOptionLatestValueWins) {
  const int64_t level = 7;
  const int64_t name = 8;
  const std::string first = "first";
  const std::string second = "second";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_socket_option_bytes(
      filter_.get(), level, name, envoy_dynamic_module_type_socket_option_state_Bound,
      envoy_dynamic_module_type_socket_direction_Upstream, {first.data(), first.size()}));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_socket_option_bytes(
      filter_.get(), level, name, envoy_dynamic_module_type_socket_option_state_Bound,
      envoy_dynamic_module_type_socket_direction_Upstream, {second.data(), second.size()}));

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_socket_option_bytes(
      filter_.get(), level, name, envoy_dynamic_module_type_socket_option_state_Bound,
      envoy_dynamic_module_type_socket_direction_Upstream, &result));
  EXPECT_EQ(second, std::string(result.ptr, result.length));
}

// A module that sets the same int option twice reads back the latest value, not the first stored.
TEST_F(DynamicModuleHttpFilterTest, SocketOptionIntLatestValueWins) {
  const int64_t level = 11;
  const int64_t name = 12;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_socket_option_int(
      filter_.get(), level, name, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Upstream, 100));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_socket_option_int(
      filter_.get(), level, name, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Upstream, 200));

  int64_t result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_socket_option_int(
      filter_.get(), level, name, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Upstream, &result));
  EXPECT_EQ(200, result);
}

// A bytes option view keeps a stable address as more options are appended, so a module holding the
// view never reads freed memory where the old vector backed store would have reallocated.
TEST_F(DynamicModuleHttpFilterTest, SocketOptionBytesViewSurvivesAppends) {
  const int64_t level = 9;
  const int64_t name = 10;
  const std::string value = "stable-bytes";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_socket_option_bytes(
      filter_.get(), level, name, envoy_dynamic_module_type_socket_option_state_Bound,
      envoy_dynamic_module_type_socket_direction_Upstream, {value.data(), value.size()}));

  envoy_dynamic_module_type_envoy_buffer first_view;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_socket_option_bytes(
      filter_.get(), level, name, envoy_dynamic_module_type_socket_option_state_Bound,
      envoy_dynamic_module_type_socket_direction_Upstream, &first_view));
  const char* first_ptr = first_view.ptr;

  // Append enough options to force a reallocation of the old vector backed store.
  for (int64_t i = 0; i < 256; ++i) {
    const std::string filler = "filler";
    EXPECT_TRUE(envoy_dynamic_module_callback_http_set_socket_option_bytes(
        filter_.get(), 1000 + i, 1000 + i, envoy_dynamic_module_type_socket_option_state_Bound,
        envoy_dynamic_module_type_socket_direction_Upstream, {filler.data(), filler.size()}));
  }

  envoy_dynamic_module_type_envoy_buffer second_view;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_socket_option_bytes(
      filter_.get(), level, name, envoy_dynamic_module_type_socket_option_state_Bound,
      envoy_dynamic_module_type_socket_direction_Upstream, &second_view));
  // The stored element never moved, so the address is unchanged and the bytes are intact.
  EXPECT_EQ(first_ptr, second_view.ptr);
  EXPECT_EQ(value, std::string(second_view.ptr, second_view.length));
}

TEST_F(DynamicModuleHttpFilterTest, SocketOptionDirectionDifferentiation) {
  // Set the same option with different directions - they should be stored separately.
  const int64_t level = 1;
  const int64_t name = 2;
  const int64_t upstream_value = 100;
  const int64_t downstream_value = 200;

  // Set up connection mock for downstream socket option
  NiceMock<Network::MockConnection> connection;
  EXPECT_CALL(decoder_callbacks_, connection())
      .WillRepeatedly(
          testing::Return(makeOptRef(dynamic_cast<const Network::Connection&>(connection))));
  EXPECT_CALL(connection, setSocketOption(_, _)).WillRepeatedly(testing::Return(true));

  // Set upstream socket option.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_socket_option_int(
      filter_.get(), level, name, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Upstream, upstream_value));

  // Set downstream socket option with same level/name/state but different direction.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_socket_option_int(
      filter_.get(), level, name, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Downstream, downstream_value));

  // Verify each direction returns its own value.
  int64_t result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_socket_option_int(
      filter_.get(), level, name, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Upstream, &result));
  EXPECT_EQ(upstream_value, result);

  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_socket_option_int(
      filter_.get(), level, name, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Downstream, &result));
  EXPECT_EQ(downstream_value, result);
}

TEST_F(DynamicModuleHttpFilterTest, DownstreamSocketOptionNoConnection) {
  // Test that setting downstream socket option fails when there is no connection.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks_no_conn;
  EXPECT_CALL(callbacks_no_conn, connection()).WillRepeatedly(testing::Return(std::nullopt));
  filter_->setDecoderFilterCallbacks(callbacks_no_conn);

  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_socket_option_int(
      filter_.get(), 1, 2, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Downstream, 100));
}

TEST_F(DynamicModuleHttpFilterTest, DownstreamSocketOptionBytesWithConnection) {
  // Test downstream bytes socket option with a mock connection.
  NiceMock<Network::MockConnection> connection;
  EXPECT_CALL(decoder_callbacks_, connection())
      .WillRepeatedly(
          testing::Return(makeOptRef(dynamic_cast<const Network::Connection&>(connection))));
  EXPECT_CALL(connection, setSocketOption(_, _)).WillRepeatedly(testing::Return(true));

  const std::string value = "downstream-bytes";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_socket_option_bytes(
      filter_.get(), 1, 2, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Downstream, {value.data(), value.size()}));

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_socket_option_bytes(
      filter_.get(), 1, 2, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Downstream, &result));
  EXPECT_EQ(value, std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleHttpFilterTest, DownstreamSocketOptionSetFailure) {
  // Test that setting downstream socket option fails when the underlying socket call fails.
  NiceMock<Network::MockConnection> connection;
  EXPECT_CALL(decoder_callbacks_, connection())
      .WillRepeatedly(
          testing::Return(makeOptRef(dynamic_cast<const Network::Connection&>(connection))));
  EXPECT_CALL(connection, setSocketOption(_, _)).WillRepeatedly(testing::Return(false));

  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_socket_option_int(
      filter_.get(), 1, 2, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Downstream, 100));
}

TEST_F(DynamicModuleHttpFilterTest, DownstreamSocketOptionBytesNoConnection) {
  // Test that setting downstream bytes socket option fails when there is no connection.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks_no_conn;
  EXPECT_CALL(callbacks_no_conn, connection()).WillRepeatedly(testing::Return(std::nullopt));
  filter_->setDecoderFilterCallbacks(callbacks_no_conn);

  const std::string value = "test-bytes";
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_socket_option_bytes(
      filter_.get(), 1, 2, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Downstream, {value.data(), value.size()}));
}

TEST_F(DynamicModuleHttpFilterTest, DownstreamSocketOptionBytesSetFailure) {
  // Test that setting downstream bytes socket option fails when the underlying socket call fails.
  NiceMock<Network::MockConnection> connection;
  EXPECT_CALL(decoder_callbacks_, connection())
      .WillRepeatedly(
          testing::Return(makeOptRef(dynamic_cast<const Network::Connection&>(connection))));
  EXPECT_CALL(connection, setSocketOption(_, _)).WillRepeatedly(testing::Return(false));

  const std::string value = "test-bytes";
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_socket_option_bytes(
      filter_.get(), 1, 2, envoy_dynamic_module_type_socket_option_state_Prebind,
      envoy_dynamic_module_type_socket_direction_Downstream, {value.data(), value.size()}));
}

TEST(ABIImpl, SetDynamicMetadataStruct) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(stream_info, dynamicMetadata()).WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(testing::Const(stream_info), dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  filter.setDecoderFilterCallbacks(callbacks);

  const std::string ns = "foo";

  // A nested Struct ({"outer": {"inner": "value"}}) round-trips into the namespace.
  Protobuf::Struct input;
  Protobuf::Struct nested;
  (*nested.mutable_fields())["inner"].set_string_value("value");
  (*input.mutable_fields())["outer"].mutable_struct_value()->CopyFrom(nested);
  std::string serialized;
  ASSERT_TRUE(input.SerializeToString(&serialized));
  envoy_dynamic_module_callback_http_set_dynamic_metadata_struct(
      &filter, {ns.data(), ns.size()}, {serialized.data(), serialized.size()});

  ASSERT_TRUE(metadata.filter_metadata().contains(ns));
  EXPECT_THAT(metadata.filter_metadata().at(ns).fields(),
              UnorderedElementsAre(
                  IsStructStruct("outer", UnorderedElementsAre(IsStructString("inner", "value")))));

  // A second struct is merged in: new keys are added, existing keys are preserved.
  Protobuf::Struct second;
  (*second.mutable_fields())["extra"].set_string_value("bar");
  std::string serialized2;
  ASSERT_TRUE(second.SerializeToString(&serialized2));
  envoy_dynamic_module_callback_http_set_dynamic_metadata_struct(
      &filter, {ns.data(), ns.size()}, {serialized2.data(), serialized2.size()});
  EXPECT_THAT(metadata.filter_metadata().at(ns).fields(),
              UnorderedElementsAre(IsStructString("extra", "bar"), IsStructStruct("outer", _)));

  // A buffer that does not parse as a google.protobuf.Struct is a no-op (wire type 7 is invalid).
  const std::string garbage("\x0f", 1);
  envoy_dynamic_module_callback_http_set_dynamic_metadata_struct(&filter, {ns.data(), ns.size()},
                                                                 {garbage.data(), garbage.size()});
  EXPECT_THAT(metadata.filter_metadata().at(ns).fields(),
              UnorderedElementsAre(IsStructString("extra", "bar"), IsStructStruct("outer", _)));
}

TEST(ABIImpl, DynamicTypedMetadata) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  envoy_dynamic_module_type_envoy_buffer type_url{nullptr, 0};
  envoy_dynamic_module_type_envoy_buffer value{nullptr, 0};
  const std::string ns = "foo";
  // Without callbacks, the metadata source is unavailable.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_typed_metadata(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()}, &type_url,
      &value));
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(stream_info, dynamicMetadata()).WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(testing::Const(stream_info), dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  filter.setDecoderFilterCallbacks(callbacks);

  // The metadata source is available, but the requested namespace does not exist.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_typed_metadata(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()}, &type_url,
      &value));

  // A packed Any round-trips into typed_filter_metadata with its type_url preserved.
  Protobuf::StringValue payload;
  payload.set_value("hello");
  Protobuf::Any any;
  ASSERT_TRUE(any.PackFrom(payload));
  std::string serialized;
  ASSERT_TRUE(any.SerializeToString(&serialized));
  envoy_dynamic_module_callback_http_set_dynamic_typed_metadata(
      &filter, {ns.data(), ns.size()}, {serialized.data(), serialized.size()});

  ASSERT_TRUE(metadata.typed_filter_metadata().contains(ns));
  Protobuf::StringValue unpacked;
  ASSERT_TRUE(metadata.typed_filter_metadata().at(ns).UnpackTo(&unpacked));
  EXPECT_EQ(unpacked.value(), "hello");

  ASSERT_TRUE(envoy_dynamic_module_callback_http_get_typed_metadata(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()}, &type_url,
      &value));
  EXPECT_EQ(absl::string_view(type_url.ptr, type_url.length), any.type_url());
  EXPECT_EQ(absl::string_view(value.ptr, value.length), any.value());
  const auto& stored = metadata.typed_filter_metadata().at(ns);
  EXPECT_EQ(type_url.ptr, stored.type_url().data());
  EXPECT_EQ(value.ptr, stored.value().data());

  // Decode the concrete message directly from the borrowed payload, after checking its type.
  ASSERT_EQ(absl::string_view(type_url.ptr, type_url.length),
            "type.googleapis.com/google.protobuf.StringValue");
  Protobuf::StringValue decoded;
  ASSERT_TRUE(decoded.ParseFromArray(value.ptr, static_cast<int>(value.length)));
  EXPECT_EQ(decoded.value(), "hello");

  const std::string absent = "absent";
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_typed_metadata(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {absent.data(), absent.size()},
      &type_url, &value));

  const std::string empty = "empty";
  (*metadata.mutable_typed_filter_metadata())[empty] = Protobuf::Any();
  ASSERT_TRUE(envoy_dynamic_module_callback_http_get_typed_metadata(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {empty.data(), empty.size()},
      &type_url, &value));
  EXPECT_EQ(type_url.length, 0);
  EXPECT_EQ(value.length, 0);

  // A buffer that does not parse as a google.protobuf.Any is a no-op (wire type 7 is invalid).
  const std::string garbage("\x0f", 1);
  envoy_dynamic_module_callback_http_set_dynamic_typed_metadata(&filter, {ns.data(), ns.size()},
                                                                {garbage.data(), garbage.size()});
  Protobuf::StringValue still;
  ASSERT_TRUE(metadata.typed_filter_metadata().at(ns).UnpackTo(&still));
  EXPECT_EQ(still.value(), "hello");
}

TEST(ABIImpl, metadata) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  const std::string namespace_str = "foo";
  const std::string key_str = "key";
  double value = 42;
  const std::string value_str = "value";

  double result_number = 0;
  envoy_dynamic_module_type_envoy_buffer result_buffer = {nullptr, 0};

  // No stream info.
  // TODO(wbpcode): this should never happen in practice.
  envoy_dynamic_module_callback_http_set_dynamic_metadata_number(
      &filter, {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      value);
  envoy_dynamic_module_callback_http_set_dynamic_metadata_string(
      &filter, {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      {value_str.data(), value_str.size()});
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_number(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
      {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      &result_number));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
      {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      &result_buffer));

  // No namespace.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(stream_info, dynamicMetadata()).WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(callbacks, clusterInfo())
      .WillRepeatedly(testing::Return(OptRef<const Upstream::ClusterInfo>{}));
  EXPECT_CALL(stream_info, route()).WillRepeatedly(testing::Return(OptRef<const Router::Route>{}));
  EXPECT_CALL(stream_info, upstreamInfo()).WillRepeatedly(testing::Return(nullptr));
  EXPECT_CALL(testing::Const(stream_info), dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  filter.setDecoderFilterCallbacks(callbacks);
  // Only tests get methods as setters create the namespace.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_number(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
      {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      &result_number));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
      {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      &result_buffer));
  // Test no metadata on all sources.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Cluster,
      {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      &result_buffer));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Route,
      {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      &result_buffer));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Host,
      {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      &result_buffer));

  // With namespace but non existing key.
  const std::string non_existing_key = "non_existing";
  // This will create the namespace.
  envoy_dynamic_module_callback_http_set_dynamic_metadata_number(
      &filter, {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      value);
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_number(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
      {namespace_str.data(), namespace_str.size()},
      {non_existing_key.data(), non_existing_key.size()}, &result_number));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
      {namespace_str.data(), namespace_str.size()},
      {non_existing_key.data(), non_existing_key.size()}, &result_buffer));

  // With namespace and key.
  envoy_dynamic_module_callback_http_set_dynamic_metadata_number(
      &filter, {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      value);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_number(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
      {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      &result_number));
  EXPECT_EQ(result_number, value);
  // Wrong type.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
      {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      &result_buffer));

  envoy_dynamic_module_callback_http_set_dynamic_metadata_string(
      &filter, {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      {value_str.data(), value_str.size()});
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
      {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      &result_buffer));
  EXPECT_EQ(absl::string_view(result_buffer.ptr, result_buffer.length), value_str);
  // Wrong type.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_number(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
      {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      &result_number));

  // lbEndpoints metadata.
  const std::string host_key = "host_key";
  const std::string host_value = "host_value";
  const std::string lbendpoint_key = "lbendpoint_key";
  const std::string lbendpoint_value = "lbendpoint_value";
  auto upstream_info = std::make_shared<StreamInfo::MockUpstreamInfo>();
  auto upstream_host = std::make_shared<Upstream::MockHostDescription>();
  EXPECT_CALL(*upstream_info, upstreamHost).WillRepeatedly(testing::Return(upstream_host));
  auto host_metadata = std::make_shared<envoy::config::core::v3::Metadata>();
  host_metadata->mutable_filter_metadata()->insert({namespace_str, Protobuf::Struct()});
  Protobuf::Value host_value_proto;
  host_value_proto.set_string_value(host_value);
  host_metadata->mutable_filter_metadata()
      ->at(namespace_str)
      .mutable_fields()
      ->insert({host_key, host_value_proto});
  EXPECT_CALL(*upstream_host, metadata()).WillRepeatedly(testing::Return(host_metadata));
  auto locality_metadata = std::make_shared<envoy::config::core::v3::Metadata>();
  locality_metadata->mutable_filter_metadata()->insert({namespace_str, Protobuf::Struct()});
  Protobuf::Value lbendpoint_value_proto;
  lbendpoint_value_proto.set_string_value(lbendpoint_value);
  locality_metadata->mutable_filter_metadata()
      ->at(namespace_str)
      .mutable_fields()
      ->insert({lbendpoint_key, lbendpoint_value_proto});
  EXPECT_CALL(*upstream_host, localityMetadata())
      .WillRepeatedly(testing::Return(locality_metadata));
  EXPECT_CALL(stream_info, upstreamInfo()).WillRepeatedly(testing::Return(upstream_info));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Host,
      {namespace_str.data(), namespace_str.size()}, {host_key.data(), host_key.size()},
      &result_buffer));
  EXPECT_EQ(absl::string_view(result_buffer.ptr, result_buffer.length), host_value);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_HostLocality,
      {namespace_str.data(), namespace_str.size()}, {lbendpoint_key.data(), lbendpoint_key.size()},
      &result_buffer));
  EXPECT_EQ(absl::string_view(result_buffer.ptr, result_buffer.length), lbendpoint_value);
}

// Host and locality metadata snapshots accumulate in the metadata scratch across getters in one
// hook so earlier views stay valid, and the scratch is cleared when the outermost hook returns.
TEST(ABIImpl, metadata_scratch_retains_snapshots_until_outermost_hook) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  const std::string namespace_str = "foo";
  const std::string host_key = "host_key";
  const std::string locality_key = "locality_key";

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  filter.setDecoderFilterCallbacks(callbacks);

  auto upstream_info = std::make_shared<StreamInfo::MockUpstreamInfo>();
  auto upstream_host = std::make_shared<Upstream::MockHostDescription>();
  EXPECT_CALL(*upstream_info, upstreamHost).WillRepeatedly(testing::Return(upstream_host));
  EXPECT_CALL(stream_info, upstreamInfo()).WillRepeatedly(testing::Return(upstream_info));

  auto host_metadata = std::make_shared<envoy::config::core::v3::Metadata>();
  host_metadata->mutable_filter_metadata()->insert({namespace_str, Protobuf::Struct()});
  Protobuf::Value host_value_proto;
  host_value_proto.set_string_value("host_value");
  host_metadata->mutable_filter_metadata()
      ->at(namespace_str)
      .mutable_fields()
      ->insert({host_key, host_value_proto});
  EXPECT_CALL(*upstream_host, metadata()).WillRepeatedly(testing::Return(host_metadata));

  auto locality_metadata = std::make_shared<envoy::config::core::v3::Metadata>();
  locality_metadata->mutable_filter_metadata()->insert({namespace_str, Protobuf::Struct()});
  Protobuf::Value locality_value_proto;
  locality_value_proto.set_string_value("locality_value");
  locality_metadata->mutable_filter_metadata()
      ->at(namespace_str)
      .mutable_fields()
      ->insert({locality_key, locality_value_proto});
  EXPECT_CALL(*upstream_host, localityMetadata())
      .WillRepeatedly(testing::Return(locality_metadata));

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  {
    DynamicModuleHttpFilter::HookScope hook(filter);
    EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_string(
        &filter, envoy_dynamic_module_type_metadata_source_Host,
        {namespace_str.data(), namespace_str.size()}, {host_key.data(), host_key.size()}, &result));
    EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_string(
        &filter, envoy_dynamic_module_type_metadata_source_HostLocality,
        {namespace_str.data(), namespace_str.size()}, {locality_key.data(), locality_key.size()},
        &result));
    // Both snapshots are retained so an earlier metadata view is not freed by a later getter.
    EXPECT_EQ(filter.metadataScratchSizeForTest(), 2);
  }
  // The outermost hook clears the metadata scratch.
  EXPECT_EQ(filter.metadataScratchSizeForTest(), 0);
}

TEST(ABIImpl, metadata_bool) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  const std::string namespace_str = "foo";
  const std::string key_str = "key";

  bool result_bool = false;
  double result_number = 0;
  envoy_dynamic_module_type_envoy_buffer result_buffer = {nullptr, 0};

  // No stream info.
  envoy_dynamic_module_callback_http_set_dynamic_metadata_bool(
      &filter, {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      true);
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_bool(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
      {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      &result_bool));

  // With stream info.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(stream_info, dynamicMetadata()).WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(callbacks, clusterInfo())
      .WillRepeatedly(testing::Return(OptRef<const Upstream::ClusterInfo>{}));
  EXPECT_CALL(stream_info, route()).WillRepeatedly(testing::Return(OptRef<const Router::Route>{}));
  EXPECT_CALL(stream_info, upstreamInfo()).WillRepeatedly(testing::Return(nullptr));
  EXPECT_CALL(testing::Const(stream_info), dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  filter.setDecoderFilterCallbacks(callbacks);

  // Set bool and get it back.
  envoy_dynamic_module_callback_http_set_dynamic_metadata_bool(
      &filter, {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      true);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_bool(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
      {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      &result_bool));
  EXPECT_TRUE(result_bool);

  // Set false.
  envoy_dynamic_module_callback_http_set_dynamic_metadata_bool(
      &filter, {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      false);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_bool(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
      {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      &result_bool));
  EXPECT_FALSE(result_bool);

  // Type mismatch: set bool, try get as number.
  envoy_dynamic_module_callback_http_set_dynamic_metadata_bool(
      &filter, {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      true);
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_number(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
      {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      &result_number));

  // Type mismatch: set bool, try get as string.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
      {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      &result_buffer));

  // Type mismatch: set number, try get as bool.
  envoy_dynamic_module_callback_http_set_dynamic_metadata_number(
      &filter, {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      42.0);
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_bool(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
      {namespace_str.data(), namespace_str.size()}, {key_str.data(), key_str.size()},
      &result_bool));
}

// The batch and bool setters replace the whole value under each key they write, whatever kind of
// value the key held, and leave every other key in the namespace as it was.
TEST(ABIImpl, metadata_setters_replace_values_of_every_kind) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(stream_info, dynamicMetadata()).WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(testing::Const(stream_info), dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  filter.setDecoderFilterCallbacks(callbacks);

  Protobuf::Struct seed;
  TestUtility::loadFromYaml(R"EOF(
struct: {inner: old}
list: [old]
number: 7
string: old
bool: true
none: null
untouched: {keep: me}
)EOF",
                            seed);
  ASSERT_EQ(seed.fields().at("bool").kind_case(), Protobuf::Value::kBoolValue);
  ASSERT_EQ(seed.fields().at("none").kind_case(), Protobuf::Value::kNullValue);
  std::string serialized;
  ASSERT_TRUE(seed.SerializeToString(&serialized));
  const std::string batch_ns = "batch_ns";
  const std::string bool_ns = "bool_ns";
  for (const std::string& ns : {batch_ns, bool_ns}) {
    envoy_dynamic_module_callback_http_set_dynamic_metadata_struct(
        &filter, {ns.data(), ns.size()}, {serialized.data(), serialized.size()});
  }

  // The second entry for "struct" wins over the first.
  std::vector<envoy_dynamic_module_type_module_key_value_pair> entries = {
      {"struct", 6, "first", 5}, {"list", 4, "l1", 2}, {"number", 6, "n1", 2},
      {"string", 6, "s1", 2},    {"bool", 4, "b1", 2}, {"none", 4, "z1", 2},
      {"struct", 6, "last", 4},  {"new", 3, "v1", 2},
  };
  envoy_dynamic_module_callback_http_set_dynamic_metadata_string_batch(
      &filter, {batch_ns.data(), batch_ns.size()}, entries.data(), entries.size());
  Protobuf::Struct expected_batch;
  TestUtility::loadFromYaml(R"EOF(
struct: last
list: l1
number: n1
string: s1
bool: b1
none: z1
new: v1
untouched: {keep: me}
)EOF",
                            expected_batch);
  EXPECT_THAT(metadata.filter_metadata().at(batch_ns), ProtoEq(expected_batch));

  envoy_dynamic_module_callback_http_set_dynamic_metadata_bool(
      &filter, {bool_ns.data(), bool_ns.size()}, {"struct", 6}, true);
  envoy_dynamic_module_callback_http_set_dynamic_metadata_bool(
      &filter, {bool_ns.data(), bool_ns.size()}, {"list", 4}, false);
  envoy_dynamic_module_callback_http_set_dynamic_metadata_bool(
      &filter, {bool_ns.data(), bool_ns.size()}, {"number", 6}, true);
  envoy_dynamic_module_callback_http_set_dynamic_metadata_bool(
      &filter, {bool_ns.data(), bool_ns.size()}, {"string", 6}, false);
  envoy_dynamic_module_callback_http_set_dynamic_metadata_bool(
      &filter, {bool_ns.data(), bool_ns.size()}, {"bool", 4}, false);
  envoy_dynamic_module_callback_http_set_dynamic_metadata_bool(
      &filter, {bool_ns.data(), bool_ns.size()}, {"none", 4}, true);
  envoy_dynamic_module_callback_http_set_dynamic_metadata_bool(
      &filter, {bool_ns.data(), bool_ns.size()}, {"new", 3}, true);
  Protobuf::Struct expected_bool;
  TestUtility::loadFromYaml(R"EOF(
struct: true
list: false
number: true
string: false
bool: false
none: true
new: true
untouched: {keep: me}
)EOF",
                            expected_bool);
  EXPECT_THAT(metadata.filter_metadata().at(bool_ns), ProtoEq(expected_bool));
}

TEST(ABIImpl, metadata_keys) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  const std::string namespace_str = "foo";

  // No stream info.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_metadata_keys_count(
                &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
                {namespace_str.data(), namespace_str.size()}),
            0);
  // No stream info: get_metadata_keys returns false.
  std::vector<envoy_dynamic_module_type_envoy_buffer> no_keys(1);
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_keys(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
      {namespace_str.data(), namespace_str.size()}, no_keys.data()));

  // With stream info.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(stream_info, dynamicMetadata()).WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(callbacks, clusterInfo())
      .WillRepeatedly(testing::Return(OptRef<const Upstream::ClusterInfo>{}));
  EXPECT_CALL(stream_info, route()).WillRepeatedly(testing::Return(OptRef<const Router::Route>{}));
  EXPECT_CALL(stream_info, upstreamInfo()).WillRepeatedly(testing::Return(nullptr));
  EXPECT_CALL(testing::Const(stream_info), dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  filter.setDecoderFilterCallbacks(callbacks);

  // No namespace returns 0.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_metadata_keys_count(
                &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
                {namespace_str.data(), namespace_str.size()}),
            0);

  // Set multiple keys.
  envoy_dynamic_module_callback_http_set_dynamic_metadata_number(
      &filter, {namespace_str.data(), namespace_str.size()}, {"key1", 4}, 1.0);
  envoy_dynamic_module_callback_http_set_dynamic_metadata_string(
      &filter, {namespace_str.data(), namespace_str.size()}, {"key2", 4}, {"val", 3});
  envoy_dynamic_module_callback_http_set_dynamic_metadata_bool(
      &filter, {namespace_str.data(), namespace_str.size()}, {"key3", 4}, true);

  // Should have 3 keys.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_metadata_keys_count(
                &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
                {namespace_str.data(), namespace_str.size()}),
            3);

  // Get keys.
  std::vector<envoy_dynamic_module_type_envoy_buffer> keys(3);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_keys(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic,
      {namespace_str.data(), namespace_str.size()}, keys.data()));

  // Collect key names and verify all three are present.
  std::set<std::string> key_names;
  for (const auto& key : keys) {
    key_names.insert(std::string(key.ptr, key.length));
  }
  EXPECT_THAT(key_names, Contains("key1"));
  EXPECT_THAT(key_names, Contains("key2"));
  EXPECT_THAT(key_names, Contains("key3"));
}

TEST(ABIImpl, metadata_namespaces) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};

  // No stream info.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_metadata_namespaces_count(
                &filter, envoy_dynamic_module_type_metadata_source_Dynamic),
            0);
  // No stream info: get_metadata_namespaces returns false.
  std::vector<envoy_dynamic_module_type_envoy_buffer> no_ns(1);
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_namespaces(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, no_ns.data()));

  // With stream info.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(stream_info, dynamicMetadata()).WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(callbacks, clusterInfo())
      .WillRepeatedly(testing::Return(OptRef<const Upstream::ClusterInfo>{}));
  EXPECT_CALL(stream_info, route()).WillRepeatedly(testing::Return(OptRef<const Router::Route>{}));
  EXPECT_CALL(stream_info, upstreamInfo()).WillRepeatedly(testing::Return(nullptr));
  EXPECT_CALL(testing::Const(stream_info), dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  filter.setDecoderFilterCallbacks(callbacks);

  // No namespaces initially.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_metadata_namespaces_count(
                &filter, envoy_dynamic_module_type_metadata_source_Dynamic),
            0);

  // Set keys in multiple namespaces.
  envoy_dynamic_module_callback_http_set_dynamic_metadata_number(&filter, {"ns1", 3}, {"key", 3},
                                                                 1.0);
  envoy_dynamic_module_callback_http_set_dynamic_metadata_string(&filter, {"ns2", 3}, {"key", 3},
                                                                 {"val", 3});
  envoy_dynamic_module_callback_http_set_dynamic_metadata_bool(&filter, {"ns3", 3}, {"key", 3},
                                                               true);

  // Should have 3 namespaces.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_metadata_namespaces_count(
                &filter, envoy_dynamic_module_type_metadata_source_Dynamic),
            3);

  // Get namespaces.
  std::vector<envoy_dynamic_module_type_envoy_buffer> namespaces(3);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_namespaces(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, namespaces.data()));

  std::set<std::string> ns_names;
  for (const auto& ns : namespaces) {
    ns_names.insert(std::string(ns.ptr, ns.length));
  }
  EXPECT_THAT(ns_names, Contains("ns1"));
  EXPECT_THAT(ns_names, Contains("ns2"));
  EXPECT_THAT(ns_names, Contains("ns3"));
}

TEST(ABIImpl, metadata_string_batch) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};

  const std::string ns = "batch_ns";
  std::vector<envoy_dynamic_module_type_module_key_value_pair> entries = {
      {"k1", 2, "v1", 2},
      {"k2", 2, "v2", 2},
  };

  // Without stream info the batch set is a no-op and must not crash or create a namespace.
  envoy_dynamic_module_callback_http_set_dynamic_metadata_string_batch(
      &filter, {ns.data(), ns.size()}, entries.data(), entries.size());
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_metadata_namespaces_count(
                &filter, envoy_dynamic_module_type_metadata_source_Dynamic),
            0);

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(stream_info, dynamicMetadata()).WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(testing::Const(stream_info), dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  filter.setDecoderFilterCallbacks(callbacks);

  envoy_dynamic_module_type_envoy_buffer result_buffer = {nullptr, 0};

  // An empty batch is a no-op and must not create the namespace.
  envoy_dynamic_module_callback_http_set_dynamic_metadata_string_batch(
      &filter, {ns.data(), ns.size()}, nullptr, 0);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_metadata_namespaces_count(
                &filter, envoy_dynamic_module_type_metadata_source_Dynamic),
            0);

  // A batch creates the namespace once and sets every entry.
  envoy_dynamic_module_callback_http_set_dynamic_metadata_string_batch(
      &filter, {ns.data(), ns.size()}, entries.data(), entries.size());
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_metadata_namespaces_count(
                &filter, envoy_dynamic_module_type_metadata_source_Dynamic),
            1);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()}, {"k1", 2},
      &result_buffer));
  EXPECT_EQ(absl::string_view(result_buffer.ptr, result_buffer.length), "v1");
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()}, {"k2", 2},
      &result_buffer));
  EXPECT_EQ(absl::string_view(result_buffer.ptr, result_buffer.length), "v2");

  // A batch overwrites an existing key and merges new keys while leaving untouched keys intact,
  // matching the merge semantics of sequential single-key sets.
  envoy_dynamic_module_callback_http_set_dynamic_metadata_string(&filter, {ns.data(), ns.size()},
                                                                 {"k1", 2}, {"old", 3});
  std::vector<envoy_dynamic_module_type_module_key_value_pair> overwrite = {
      {"k1", 2, "new", 3},
      {"k3", 2, "v3", 2},
  };
  envoy_dynamic_module_callback_http_set_dynamic_metadata_string_batch(
      &filter, {ns.data(), ns.size()}, overwrite.data(), overwrite.size());
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()}, {"k1", 2},
      &result_buffer));
  EXPECT_EQ(absl::string_view(result_buffer.ptr, result_buffer.length), "new");
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()}, {"k2", 2},
      &result_buffer));
  EXPECT_EQ(absl::string_view(result_buffer.ptr, result_buffer.length), "v2");
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()}, {"k3", 2},
      &result_buffer));
  EXPECT_EQ(absl::string_view(result_buffer.ptr, result_buffer.length), "v3");

  // Within a single batch, a later entry with a duplicate key wins.
  std::vector<envoy_dynamic_module_type_module_key_value_pair> dup = {
      {"dup", 3, "first", 5},
      {"dup", 3, "last", 4},
  };
  envoy_dynamic_module_callback_http_set_dynamic_metadata_string_batch(
      &filter, {ns.data(), ns.size()}, dup.data(), dup.size());
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {"dup", 3}, &result_buffer));
  EXPECT_EQ(absl::string_view(result_buffer.ptr, result_buffer.length), "last");

  // A single-entry batch sets exactly that one entry.
  std::vector<envoy_dynamic_module_type_module_key_value_pair> single = {{"solo", 4, "alone", 5}};
  envoy_dynamic_module_callback_http_set_dynamic_metadata_string_batch(
      &filter, {ns.data(), ns.size()}, single.data(), single.size());
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {"solo", 4}, &result_buffer));
  EXPECT_EQ(absl::string_view(result_buffer.ptr, result_buffer.length), "alone");

  // A zero-length value is set as an empty string rather than skipped.
  std::vector<envoy_dynamic_module_type_module_key_value_pair> empty_value = {{"empty", 5, "", 0}};
  envoy_dynamic_module_callback_http_set_dynamic_metadata_string_batch(
      &filter, {ns.data(), ns.size()}, empty_value.data(), empty_value.size());
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {"empty", 5}, &result_buffer));
  EXPECT_EQ(absl::string_view(result_buffer.ptr, result_buffer.length), "");

  // A batch overwrites a pre-existing number value with a string, matching the replacement that
  // sequential single-key sets produce.
  envoy_dynamic_module_callback_http_set_dynamic_metadata_number(&filter, {ns.data(), ns.size()},
                                                                 {"num", 3}, 7.0);
  std::vector<envoy_dynamic_module_type_module_key_value_pair> over_num = {{"num", 3, "str", 3}};
  envoy_dynamic_module_callback_http_set_dynamic_metadata_string_batch(
      &filter, {ns.data(), ns.size()}, over_num.data(), over_num.size());
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {"num", 3}, &result_buffer));
  EXPECT_EQ(absl::string_view(result_buffer.ptr, result_buffer.length), "str");
}

TEST(ABIImpl, NestedMetadata) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  const absl::string_view namespace_name = "envoy.filters.http.jwt_authn";
  const envoy_dynamic_module_type_module_buffer ns = {namespace_name.data(), namespace_name.size()};
  const auto source = envoy_dynamic_module_type_metadata_source_Dynamic;
  using PathComponent = envoy_dynamic_module_type_module_metadata_path_component;
  constexpr auto Key = envoy_dynamic_module_type_metadata_path_component_kind_Key;
  constexpr auto Index = envoy_dynamic_module_type_metadata_path_component_kind_Index;
  auto make_path = [](std::initializer_list<absl::string_view> keys) {
    std::vector<PathComponent> path;
    for (auto key : keys) {
      path.push_back({Key, {key.data(), key.size()}, 0});
    }
    return path;
  };
  double number = -1;
  bool boolean = true;
  size_t size = 99;
  envoy_dynamic_module_type_envoy_buffer str = {"sentinel", 8};

  // Every failure must leave the output arguments untouched.
  auto expect_failure = [&](const std::vector<PathComponent>& path) {
    EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_nested_string(
        &filter, source, ns, path.data(), path.size(), &str));
    EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_nested_number(
        &filter, source, ns, path.data(), path.size(), &number));
    EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_nested_bool(
        &filter, source, ns, path.data(), path.size(), &boolean));
    EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_nested_list_size(
        &filter, source, ns, path.data(), path.size(), &size));
    EXPECT_EQ(number, -1);
    EXPECT_TRUE(boolean);
    EXPECT_EQ(size, 99);
    EXPECT_EQ(absl::string_view(str.ptr, str.length), "sentinel");
  };
  expect_failure({});
  expect_failure(make_path({"claims", "sub"})); // No callbacks.

  testing::StrictMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  testing::StrictMock<StreamInfo::MockStreamInfo> stream_info;
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(callbacks, dispatcher()).WillRepeatedly(testing::ReturnRef(callbacks.dispatcher_));
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, dynamicMetadata()).WillRepeatedly(testing::ReturnRef(metadata));
  filter.setDecoderFilterCallbacks(callbacks);
  expect_failure(make_path({"claims", "sub"})); // Missing namespace.

  TestUtility::loadFromJson(R"EOF({
    "claims": {
      "sub": "user-123", "exp": 123, "active": false, "verified": true,
      "profile": {"role.name": "admin", "": "empty-key", "0": "numeric-key"},
      "values": ["admin", 42, false, {"items": [["nested"]]}, null, []],
      "empty": [], "null": null
    },
    "claims.sub": "literal", "top": "top-level", "": "empty-key"
  })EOF",
                            (*metadata.mutable_filter_metadata())["envoy.filters.http.jwt_authn"]);

  for (const auto& keys :
       {make_path({"claims"}), make_path({"claims", "null"}), make_path({"missing"}),
        make_path({"missing", "sub"}), make_path({"claims", "missing"}),
        make_path({"claims", "sub", "child"}), make_path({"claims", "values", "0"}),
        make_path({"claims", "null", "child"})}) {
    expect_failure(keys);
  }
  expect_failure({});

  auto path = make_path({"claims", "sub"});
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_nested_string(
      &filter, source, ns, path.data(), path.size(), &str));
  EXPECT_EQ(absl::string_view(str.ptr, str.length), "user-123");
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_nested_number(
      &filter, source, ns, path.data(), path.size(), &number));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_nested_bool(
      &filter, source, ns, path.data(), path.size(), &boolean));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_nested_list_size(
      &filter, source, ns, path.data(), path.size(), &size));

  path = make_path({"claims", "exp"});
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_nested_number(
      &filter, source, ns, path.data(), path.size(), &number));
  EXPECT_EQ(number, 123);
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_nested_string(
      &filter, source, ns, path.data(), path.size(), &str));
  path = make_path({"claims", "active"});
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_nested_bool(
      &filter, source, ns, path.data(), path.size(), &boolean));
  EXPECT_FALSE(boolean);
  path = make_path({"claims", "verified"});
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_nested_bool(
      &filter, source, ns, path.data(), path.size(), &boolean));
  EXPECT_TRUE(boolean);

  const absl::string_view role_key = absl::string_view("role.name.suffix").substr(0, 9);
  const absl::string_view empty_key;
  for (const auto& entry : std::vector<std::pair<std::vector<PathComponent>, absl::string_view>>{
           {make_path({"claims", "profile", role_key}), "admin"},
           {make_path({"claims", "profile", ""}), "empty-key"},
           {make_path({"claims", "profile", empty_key}), "empty-key"},
           {make_path({"claims", "profile", "0"}), "numeric-key"},
           {make_path({"claims.sub"}), "literal"},
           {make_path({"top"}), "top-level"},
           {make_path({empty_key}), "empty-key"}}) {
    EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_nested_string(
        &filter, source, ns, entry.first.data(), entry.first.size(), &str));
    EXPECT_EQ(absl::string_view(str.ptr, str.length), entry.second);
  }

  path = make_path({"claims", "values"});
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_nested_list_size(
      &filter, source, ns, path.data(), path.size(), &size));
  EXPECT_EQ(size, 6);
  path.push_back({Index, {"unused", 6}, 0});
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_nested_string(
      &filter, source, ns, path.data(), path.size(), &str));
  EXPECT_EQ(absl::string_view(str.ptr, str.length), "admin");
  path.back().index = 1;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_nested_number(
      &filter, source, ns, path.data(), path.size(), &number));
  EXPECT_EQ(number, 42);
  path.back().index = 2;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_nested_bool(
      &filter, source, ns, path.data(), path.size(), &boolean));
  EXPECT_FALSE(boolean);

  for (size_t index : {size_t{0}, size_t{1}, size_t{2}, size_t{3}, size_t{4}, size_t{5}, size_t{6},
                       std::numeric_limits<size_t>::max()}) {
    path.back().index = index;
    if (index != 0) {
      EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_nested_string(
          &filter, source, ns, path.data(), path.size(), &str));
    }
    if (index != 1) {
      EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_nested_number(
          &filter, source, ns, path.data(), path.size(), &number));
    }
    if (index != 2) {
      EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_nested_bool(
          &filter, source, ns, path.data(), path.size(), &boolean));
    }
  }

  // Traverse a struct in a list, then a list in that struct, then another list.
  path.back().index = 3;
  path.push_back({Key, {"items", 5}, 99});
  path.push_back({Index, {}, 0});
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_nested_list_size(
      &filter, source, ns, path.data(), path.size(), &size));
  EXPECT_EQ(size, 1);
  path.push_back({Index, {}, 0});
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_nested_string(
      &filter, source, ns, path.data(), path.size(), &str));
  EXPECT_EQ(absl::string_view(str.ptr, str.length), "nested");

  // Invalid traversal leaves every output unchanged.
  number = -1;
  boolean = true;
  size = 99;
  str = {"sentinel", 8};
  expect_failure({{Index, {}, 0}}); // Namespace is a struct.
  path = make_path({"claims", "sub"});
  const auto unknown_kind = static_cast<envoy_dynamic_module_type_metadata_path_component_kind>(2);
  path.insert(path.begin() + 1, {unknown_kind, {}, 0});
  expect_failure(path);
  for (const auto& keys :
       {make_path({"claims"}), make_path({"claims", "sub"}), make_path({"claims", "empty"})}) {
    path = keys;
    path.push_back({Index, {}, 0});
    expect_failure(path);
  }
  path = make_path({"claims", "values"});
  path.push_back({Index, {}, std::numeric_limits<size_t>::max()});
  expect_failure(path);
  path.back().index = 4; // A null value cannot be traversed.
  path.push_back({Index, {}, 0});
  expect_failure(path);

  path = make_path({"claims", "empty"});
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_nested_list_size(
      &filter, source, ns, path.data(), path.size(), &size));
  EXPECT_EQ(size, 0);
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_nested_string(&filter, source, ns,
                                                                             nullptr, 0, &str));

  // Nested traversal applies to route metadata as well as dynamic metadata.
  auto route = std::make_shared<testing::StrictMock<Router::MockRoute>>();
  TestUtility::loadFromJson(R"EOF({"claims":{"sub":"route-subject"}})EOF",
                            (*route->metadata_.mutable_filter_metadata())[namespace_name]);
  EXPECT_CALL(stream_info, route())
      .WillRepeatedly(testing::Return(OptRef<const Router::Route>(*route)));
  EXPECT_CALL(*route, metadata()).WillRepeatedly(testing::ReturnRef(route->metadata_));
  path = make_path({"claims", "sub"});
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_nested_string(
      &filter, envoy_dynamic_module_type_metadata_source_Route, ns, path.data(), path.size(),
      &str));
  EXPECT_EQ(absl::string_view(str.ptr, str.length), "route-subject");
}

TEST(ABIImpl, metadata_list) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  const std::string ns = "ns";
  const std::string num_key = "num_key";
  const std::string str_key = "str_key";
  const std::string bool_key = "bool_key";
  const std::string non_list_key = "non_list_key";

  // No stream info: add operations are no-ops and get operations return false.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_add_dynamic_metadata_list_number(
      &filter, {ns.data(), ns.size()}, {num_key.data(), num_key.size()}, 1.0));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_add_dynamic_metadata_list_string(
      &filter, {ns.data(), ns.size()}, {str_key.data(), str_key.size()}, {"hello", 5}));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_add_dynamic_metadata_list_bool(
      &filter, {ns.data(), ns.size()}, {bool_key.data(), bool_key.size()}, true));

  size_t list_size = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_list_size(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {num_key.data(), num_key.size()}, &list_size));

  // With stream info.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(stream_info, dynamicMetadata()).WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(callbacks, clusterInfo())
      .WillRepeatedly(testing::Return(OptRef<const Upstream::ClusterInfo>{}));
  EXPECT_CALL(stream_info, route()).WillRepeatedly(testing::Return(OptRef<const Router::Route>{}));
  EXPECT_CALL(stream_info, upstreamInfo()).WillRepeatedly(testing::Return(nullptr));
  EXPECT_CALL(testing::Const(stream_info), dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  filter.setDecoderFilterCallbacks(callbacks);

  // No namespace yet: get_metadata_list_size returns false.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_list_size(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {num_key.data(), num_key.size()}, &list_size));

  // Add non-list value under the key.
  envoy_dynamic_module_callback_http_set_dynamic_metadata_number(
      &filter, {ns.data(), ns.size()}, {non_list_key.data(), non_list_key.size()}, 42.0);

  // Add numbers and verify size and values.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_add_dynamic_metadata_list_number(
      &filter, {ns.data(), ns.size()}, {num_key.data(), num_key.size()}, 1.0));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_add_dynamic_metadata_list_number(
      &filter, {ns.data(), ns.size()}, {num_key.data(), num_key.size()}, 2.0));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_add_dynamic_metadata_list_number(
      &filter, {ns.data(), ns.size()}, {num_key.data(), num_key.size()}, 3.0));

  // Get list size on a non-list key returns false.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_list_size(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {non_list_key.data(), non_list_key.size()}, &list_size));

  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_list_size(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {num_key.data(), num_key.size()}, &list_size));
  EXPECT_EQ(list_size, 3);

  double num_result = 0;
  // Get list elements from the non-list key returns false.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_list_number(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {non_list_key.data(), non_list_key.size()}, 0, &num_result));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_list_number(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {num_key.data(), num_key.size()}, 0, &num_result));
  EXPECT_EQ(num_result, 1.0);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_list_number(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {num_key.data(), num_key.size()}, 1, &num_result));
  EXPECT_EQ(num_result, 2.0);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_list_number(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {num_key.data(), num_key.size()}, 2, &num_result));
  EXPECT_EQ(num_result, 3.0);
  // Out-of-range index.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_list_number(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {num_key.data(), num_key.size()}, 3, &num_result));

  // Add strings and verify.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_add_dynamic_metadata_list_string(
      &filter, {ns.data(), ns.size()}, {str_key.data(), str_key.size()}, {"hello", 5}));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_add_dynamic_metadata_list_string(
      &filter, {ns.data(), ns.size()}, {str_key.data(), str_key.size()}, {"world", 5}));

  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_list_size(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {str_key.data(), str_key.size()}, &list_size));
  EXPECT_EQ(list_size, 2);

  envoy_dynamic_module_type_envoy_buffer str_result = {nullptr, 0};
  // Get list elements from the non-list key returns false.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_list_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {non_list_key.data(), non_list_key.size()}, 0, &str_result));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_list_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {str_key.data(), str_key.size()}, 0, &str_result));
  EXPECT_EQ(absl::string_view(str_result.ptr, str_result.length), "hello");
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_list_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {str_key.data(), str_key.size()}, 1, &str_result));
  EXPECT_EQ(absl::string_view(str_result.ptr, str_result.length), "world");
  // Out-of-range index.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_list_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {str_key.data(), str_key.size()}, 2, &str_result));

  // Add bools and verify.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_add_dynamic_metadata_list_bool(
      &filter, {ns.data(), ns.size()}, {bool_key.data(), bool_key.size()}, true));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_add_dynamic_metadata_list_bool(
      &filter, {ns.data(), ns.size()}, {bool_key.data(), bool_key.size()}, false));

  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_list_size(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {bool_key.data(), bool_key.size()}, &list_size));
  EXPECT_EQ(list_size, 2);

  bool bool_result = false;
  // Get list elements from the non-list key returns false.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_list_bool(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {non_list_key.data(), non_list_key.size()}, 0, &bool_result));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_list_bool(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {bool_key.data(), bool_key.size()}, 0, &bool_result));
  EXPECT_TRUE(bool_result);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_metadata_list_bool(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {bool_key.data(), bool_key.size()}, 1, &bool_result));
  EXPECT_FALSE(bool_result);
  // Out-of-range index.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_list_bool(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {bool_key.data(), bool_key.size()}, 2, &bool_result));

  // Type mismatch: try to get number list element as string/bool.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_list_string(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {num_key.data(), num_key.size()}, 0, &str_result));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_list_bool(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {num_key.data(), num_key.size()}, 0, &bool_result));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_list_number(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {bool_key.data(), bool_key.size()}, 0, &num_result));

  // Cannot add to a key that already holds a non-list value.
  envoy_dynamic_module_callback_http_set_dynamic_metadata_number(&filter, {ns.data(), ns.size()},
                                                                 {"scalar_key", 10}, 99.0);
  EXPECT_FALSE(envoy_dynamic_module_callback_http_add_dynamic_metadata_list_number(
      &filter, {ns.data(), ns.size()}, {"scalar_key", 10}, 1.0));
  // get_metadata_list_size on a non-list key returns false.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_metadata_list_size(
      &filter, envoy_dynamic_module_type_metadata_source_Dynamic, {ns.data(), ns.size()},
      {"scalar_key", 10}, &list_size));
}

TEST(ABIImpl, attribute_bool) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  filter.setDecoderFilterCallbacks(callbacks);

  bool result = false;

  // No connection.
  auto no_connection = OptRef<const Network::Connection>();
  EXPECT_CALL(callbacks, connection()).WillRepeatedly(testing::Return(no_connection));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_get_attribute_bool(
      &filter, envoy_dynamic_module_type_attribute_id_ConnectionMtls, &result));

  // With connection, no SSL.
  NiceMock<Network::MockConnection> connection;
  auto conn_ref = OptRef<const Network::Connection>(connection);
  EXPECT_CALL(callbacks, connection()).WillRepeatedly(testing::Return(conn_ref));
  EXPECT_CALL(connection, ssl()).WillRepeatedly(testing::Return(nullptr));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_get_attribute_bool(
      &filter, envoy_dynamic_module_type_attribute_id_ConnectionMtls, &result));

  // With connection and SSL, peer cert presented.
  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  EXPECT_CALL(connection, ssl()).WillRepeatedly(testing::Return(ssl_info));
  EXPECT_CALL(*ssl_info, peerCertificatePresented()).WillRepeatedly(testing::Return(true));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_bool(
      &filter, envoy_dynamic_module_type_attribute_id_ConnectionMtls, &result));
  EXPECT_TRUE(result);

  // Peer cert not presented.
  EXPECT_CALL(*ssl_info, peerCertificatePresented()).WillRepeatedly(testing::Return(false));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_bool(
      &filter, envoy_dynamic_module_type_attribute_id_ConnectionMtls, &result));
  EXPECT_FALSE(result);

  // HealthCheck is not handled locally and is served by delegating to the shared ContextAccessor.
  EXPECT_CALL(stream_info, healthCheck()).WillRepeatedly(testing::Return(true));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_bool(
      &filter, envoy_dynamic_module_type_attribute_id_HealthCheck, &result));
  EXPECT_TRUE(result);

  // Unsupported attribute.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_get_attribute_bool(
      &filter, envoy_dynamic_module_type_attribute_id_RequestPath, &result));
}

TEST(ABIImpl, filter_state) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  const std::string key_str = "key";
  const std::string value_str = "value";

  envoy_dynamic_module_type_envoy_buffer result_buffer = {nullptr, 0};

  // No stream info.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_filter_state_bytes(
      &filter, {key_str.data(), key_str.size()}, {value_str.data(), value_str.size()}));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_filter_state_bytes(
      &filter, {key_str.data(), key_str.size()}, &result_buffer));

  // With stream info but non existing key.
  const std::string non_existing_key = "non_existing";
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter.setDecoderFilterCallbacks(callbacks);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_bytes(
      &filter, {key_str.data(), key_str.size()}, {value_str.data(), value_str.size()}));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_filter_state_bytes(
      &filter, {non_existing_key.data(), non_existing_key.size()}, &result_buffer));

  // With key.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_filter_state_bytes(
      &filter, {key_str.data(), key_str.size()}, &result_buffer));
  EXPECT_EQ(result_buffer.length, value_str.size());
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), value_str);
}

TEST(ABIImpl, filter_state_value) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  const std::string key_none = "key_none";
  const std::string val_none = "val_none";
  const std::string key_shared = "key_shared";
  const std::string val_shared = "val_shared";
  const std::string key_shared_once = "key_shared_once";
  const std::string val_shared_once = "val_shared_once";

  // No stream info.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_filter_state_value(
      &filter, {key_none.data(), key_none.size()}, {val_none.data(), val_none.size()},
      envoy_dynamic_module_type_filter_state_life_span_FilterChain,
      envoy_dynamic_module_type_filter_state_stream_sharing_None));

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter.setDecoderFilterCallbacks(callbacks);

  // Null filter state.
  auto saved_filter_state = std::move(stream_info.filter_state_);
  stream_info.filter_state_ = nullptr;
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_filter_state_value(
      &filter, {key_none.data(), key_none.size()}, {val_none.data(), val_none.size()},
      envoy_dynamic_module_type_filter_state_life_span_FilterChain,
      envoy_dynamic_module_type_filter_state_stream_sharing_None));
  stream_info.filter_state_ = std::move(saved_filter_state);

  // Store with FilterChain + None.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_value(
      &filter, {key_none.data(), key_none.size()}, {val_none.data(), val_none.size()},
      envoy_dynamic_module_type_filter_state_life_span_FilterChain,
      envoy_dynamic_module_type_filter_state_stream_sharing_None));

  // Store with Request + SharedWithUpstreamConnection.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_value(
      &filter, {key_shared.data(), key_shared.size()}, {val_shared.data(), val_shared.size()},
      envoy_dynamic_module_type_filter_state_life_span_Request,
      envoy_dynamic_module_type_filter_state_stream_sharing_SharedWithUpstreamConnection));

  // Store with Connection + SharedWithUpstreamConnectionOnce.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_value(
      &filter, {key_shared_once.data(), key_shared_once.size()},
      {val_shared_once.data(), val_shared_once.size()},
      envoy_dynamic_module_type_filter_state_life_span_Connection,
      envoy_dynamic_module_type_filter_state_stream_sharing_SharedWithUpstreamConnectionOnce));

  // Verify values can be retrieved via get_filter_state_bytes.
  envoy_dynamic_module_type_envoy_buffer result_buffer = {nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_filter_state_bytes(
      &filter, {key_none.data(), key_none.size()}, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), val_none);

  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_filter_state_bytes(
      &filter, {key_shared.data(), key_shared.size()}, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), val_shared);

  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_filter_state_bytes(
      &filter, {key_shared_once.data(), key_shared_once.size()}, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), val_shared_once);

  // Verify life_span and upstream sharing.
  EXPECT_TRUE(stream_info.filter_state_->hasDataAtOrAboveLifeSpan(
      StreamInfo::FilterState::LifeSpan::Connection));
  auto shared_objects = stream_info.filter_state_->objectsSharedWithUpstreamConnection();
  ASSERT_NE(shared_objects, nullptr);
  ASSERT_EQ(shared_objects->size(), 2);
  bool found_shared = false;
  bool found_shared_once = false;
  for (const auto& obj : *shared_objects) {
    if (obj.name_ == key_shared) {
      found_shared = true;
      EXPECT_EQ(obj.stream_sharing_,
                StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
    } else if (obj.name_ == key_shared_once) {
      found_shared_once = true;
      // SharedWithUpstreamConnectionOnce transitions to None when exported to upstream connection.
      EXPECT_EQ(obj.stream_sharing_, StreamInfo::StreamSharingMayImpactPooling::None);
    }
  }
  EXPECT_TRUE(found_shared);
  EXPECT_TRUE(found_shared_once);
}

TEST(ABIImpl, filter_state_value_conflicting_life_span) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter.setDecoderFilterCallbacks(callbacks);

  const std::string key_str = "envoy.test.http_typed_object";
  const std::string val1 = "val1";
  const std::string val2 = "val2";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_value(
      &filter, {key_str.data(), key_str.size()}, {val1.data(), val1.size()},
      envoy_dynamic_module_type_filter_state_life_span_Request,
      envoy_dynamic_module_type_filter_state_stream_sharing_None));

  // The key is held at Request, so storing it at any other life span fails and keeps the value.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_filter_state_value(
      &filter, {key_str.data(), key_str.size()}, {val2.data(), val2.size()},
      envoy_dynamic_module_type_filter_state_life_span_Connection,
      envoy_dynamic_module_type_filter_state_stream_sharing_None));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_filter_state_bytes(
      &filter, {key_str.data(), key_str.size()}, {val2.data(), val2.size()}));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_filter_state_typed(
      &filter, {key_str.data(), key_str.size()}, {val2.data(), val2.size()}));

  envoy_dynamic_module_type_envoy_buffer result_buffer = {nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_filter_state_bytes(
      &filter, {key_str.data(), key_str.size()}, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), val1);
}

TEST(ABIImpl, filter_state_value_unknown_enums) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter.setDecoderFilterCallbacks(callbacks);

  const std::string key1 = "key_unknown_lifespan";
  const std::string key2 = "key_unknown_sharing";
  const std::string val = "val";

  // A value outside the 2-bit enum range [0, 3] would be undefined behavior to load in C++, so use
  // one past the last enumerator (3).
  EXPECT_ENVOY_BUG(
      {
        EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_value(
            &filter, {key1.data(), key1.size()}, {val.data(), val.size()},
            static_cast<envoy_dynamic_module_type_filter_state_life_span>(
                envoy_dynamic_module_type_filter_state_life_span_Connection + 1),
            envoy_dynamic_module_type_filter_state_stream_sharing_None));
      },
      "unknown filter state life_span");

  EXPECT_ENVOY_BUG(
      {
        EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_value(
            &filter, {key2.data(), key2.size()}, {val.data(), val.size()},
            envoy_dynamic_module_type_filter_state_life_span_FilterChain,
            static_cast<envoy_dynamic_module_type_filter_state_stream_sharing>(
                envoy_dynamic_module_type_filter_state_stream_sharing_SharedWithUpstreamConnectionOnce +
                1)));
      },
      "unknown filter state stream_sharing");
}

TEST(ABIImpl, filter_state_fields) {
  class FieldObject : public StreamInfo::FilterState::Object {
  public:
    bool hasFieldSupport() const override { return true; }
    FieldType getField(absl::string_view field) const override {
      if (field == "name") {
        return absl::string_view(name_);
      }
      if (field == "empty") {
        return absl::string_view{};
      }
      if (field == "count") {
        return int64_t{0};
      }
      if (field == "delta") {
        return int64_t{-4294967297};
      }
      return absl::monostate{};
    }
    const std::string name_ = "example";
  };

  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  const envoy_dynamic_module_type_module_buffer key{"object", 6};
  envoy_dynamic_module_type_envoy_buffer text{"stale", 5};
  int64_t number = 42;
  auto read_string = [&](absl::string_view field) {
    return envoy_dynamic_module_callback_http_get_filter_state_field_string(
        &filter, key, {field.data(), field.size()}, &text);
  };
  auto read_int = [&](absl::string_view field) {
    return envoy_dynamic_module_callback_http_get_filter_state_field_int(
        &filter, key, {field.data(), field.size()}, &number);
  };

  EXPECT_FALSE(read_string("name"));
  EXPECT_EQ(nullptr, text.ptr);
  EXPECT_FALSE(read_int("count"));
  EXPECT_EQ(42, number);

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  filter.setDecoderFilterCallbacks(callbacks);
  EXPECT_FALSE(read_string("name"));
  EXPECT_FALSE(read_int("count"));

  auto object = std::make_shared<FieldObject>();
  stream_info.filterState()->setData("object", object, StreamInfo::FilterState::FilterChain);
  ASSERT_TRUE(read_string("name"));
  EXPECT_EQ(object->name_.data(), text.ptr);
  EXPECT_EQ(object->name_.size(), text.length);
  EXPECT_FALSE(read_string("count"));
  EXPECT_EQ(nullptr, text.ptr);
  EXPECT_EQ(0, text.length);
  EXPECT_TRUE(read_string("empty"));
  EXPECT_EQ(0, text.length);
  EXPECT_TRUE(read_int("delta"));
  EXPECT_EQ(-4294967297, number);
  EXPECT_FALSE(read_int("name"));
  EXPECT_EQ(-4294967297, number);
  EXPECT_TRUE(read_int("count"));
  EXPECT_EQ(0, number);
  EXPECT_FALSE(read_int("missing"));
  EXPECT_FALSE(read_string("missing"));
  EXPECT_EQ(0, filter.filterStateScratchSizeForTest());
}

TEST(ABIImpl, filter_state_typed) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  const std::string key_str = "envoy.test.http_typed_object";
  const std::string value_str = "test_value";

  envoy_dynamic_module_type_envoy_buffer result_buffer = {nullptr, 0};

  // No stream info.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_filter_state_typed(
      &filter, {key_str.data(), key_str.size()}, {value_str.data(), value_str.size()}));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_filter_state_typed(
      &filter, {key_str.data(), key_str.size()}, &result_buffer));

  // With stream info.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter.setDecoderFilterCallbacks(callbacks);

  // Set typed filter state.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_typed(
      &filter, {key_str.data(), key_str.size()}, {value_str.data(), value_str.size()}));

  // A serializable object does not necessarily support field access.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_filter_state_field_string(
      &filter, {key_str.data(), key_str.size()}, {"name", 4}, &result_buffer));

  // Get typed filter state.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_filter_state_typed(
      &filter, {key_str.data(), key_str.size()}, &result_buffer));
  EXPECT_EQ(result_buffer.length, value_str.size());
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), value_str);
}

TEST(ABIImpl, filter_state_typed_consecutive_getters_stay_valid) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter.setDecoderFilterCallbacks(callbacks);

  const std::string key1 = "envoy.test.http_typed_object";
  const std::string value1 = "first_value";
  const std::string key2 = "envoy.test.http_typed_object_second";
  const std::string value2 = "second_value";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_typed(
      &filter, {key1.data(), key1.size()}, {value1.data(), value1.size()}));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_typed(
      &filter, {key2.data(), key2.size()}, {value2.data(), value2.size()}));

  // Read the first value, then the second. The first view must stay valid after the second call.
  envoy_dynamic_module_type_envoy_buffer result1 = {nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_filter_state_typed(
      &filter, {key1.data(), key1.size()}, &result1));
  envoy_dynamic_module_type_envoy_buffer result2 = {nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_filter_state_typed(
      &filter, {key2.data(), key2.size()}, &result2));

  EXPECT_EQ(std::string(result1.ptr, result1.length), value1);
  EXPECT_EQ(std::string(result2.ptr, result2.length), value2);
}

TEST(ABIImpl, filter_state_typed_scratch_cleared_at_outermost_hook) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter.setDecoderFilterCallbacks(callbacks);

  const std::string key = "envoy.test.http_typed_object";
  const std::string value = "value";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_typed(
      &filter, {key.data(), key.size()}, {value.data(), value.size()}));

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  {
    DynamicModuleHttpFilter::HookScope outer(filter);
    EXPECT_TRUE(envoy_dynamic_module_callback_http_get_filter_state_typed(
        &filter, {key.data(), key.size()}, &result));
    {
      DynamicModuleHttpFilter::HookScope inner(filter);
      EXPECT_TRUE(envoy_dynamic_module_callback_http_get_filter_state_typed(
          &filter, {key.data(), key.size()}, &result));
    }
    // A nested hook does not clear the scratch.
    EXPECT_EQ(filter.filterStateScratchSizeForTest(), 2);
  }
  // The outermost hook clears the scratch.
  EXPECT_EQ(filter.filterStateScratchSizeForTest(), 0);
}

TEST(ABIImpl, filter_state_typed_no_factory) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter.setDecoderFilterCallbacks(callbacks);

  const std::string key_str = "nonexistent.factory.key";
  const std::string value_str = "some_value";
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_filter_state_typed(
      &filter, {key_str.data(), key_str.size()}, {value_str.data(), value_str.size()}));
}

TEST(ABIImpl, filter_state_typed_bad_value) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter.setDecoderFilterCallbacks(callbacks);

  const std::string key_str = "envoy.test.http_typed_object";
  const std::string value_str = "BAD_VALUE";
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_filter_state_typed(
      &filter, {key_str.data(), key_str.size()}, {value_str.data(), value_str.size()}));
}

TEST(ABIImpl, filter_state_typed_non_existing_key) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter.setDecoderFilterCallbacks(callbacks);

  const std::string key_str = "envoy.test.http_typed_object";
  envoy_dynamic_module_type_envoy_buffer result_buffer = {nullptr, 0};
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_filter_state_typed(
      &filter, {key_str.data(), key_str.size()}, &result_buffer));
}

TEST(ABIImpl, filter_state_typed_non_serializable) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter.setDecoderFilterCallbacks(callbacks);

  // Set a non-serializable typed object via the factory.
  const std::string key_str = "envoy.test.http_non_serializable_object";
  const std::string value_str = "any_value";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_typed(
      &filter, {key_str.data(), key_str.size()}, {value_str.data(), value_str.size()}));

  // Attempting to get the value should fail because serializeAsString() returns nullopt.
  envoy_dynamic_module_type_envoy_buffer result_buffer = {nullptr, 0};
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_filter_state_typed(
      &filter, {key_str.data(), key_str.size()}, &result_buffer));
}

TEST(ABIImpl, has_filter_state) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  const std::string key_str = "key";

  // No stream info.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_has_filter_state(
      &filter, {key_str.data(), key_str.size()}));

  // With stream info but non existing key.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter.setDecoderFilterCallbacks(callbacks);
  EXPECT_FALSE(envoy_dynamic_module_callback_http_has_filter_state(
      &filter, {key_str.data(), key_str.size()}));

  // After setting a bytes entry, has returns true.
  const std::string value_str = "value";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_bytes(
      &filter, {key_str.data(), key_str.size()}, {value_str.data(), value_str.size()}));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_has_filter_state(
      &filter, {key_str.data(), key_str.size()}));

  // Non-existing key still returns false.
  const std::string other_key = "other";
  EXPECT_FALSE(envoy_dynamic_module_callback_http_has_filter_state(
      &filter, {other_key.data(), other_key.size()}));
}

// Incremented by filterStateObjectDestructor; reset at the start of each test that uses it.
int filter_state_object_destructor_calls = 0;
void filterStateObjectDestructor(void* object) {
  filter_state_object_destructor_calls++;
  delete static_cast<int*>(object);
}

TEST(ABIImpl, filter_state_object) {
  filter_state_object_destructor_calls = 0;
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  const std::string key_str = "envoy.test.object";

  // No stream info: set fails, but ownership transferred to Envoy so the object is freed (not
  // leaked), and get returns null.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_filter_state_object(
      &filter, {key_str.data(), key_str.size()}, new int(42), filterStateObjectDestructor,
      envoy_dynamic_module_type_filter_state_life_span_Request));
  EXPECT_EQ(1, filter_state_object_destructor_calls);
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_http_get_filter_state_object(
                         &filter, {key_str.data(), key_str.size()}));

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter.setDecoderFilterCallbacks(callbacks);

  // Store at Request lifespan and read the same pointer back.
  auto* stored = new int(7);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_object(
      &filter, {key_str.data(), key_str.size()}, stored, filterStateObjectDestructor,
      envoy_dynamic_module_type_filter_state_life_span_Request));
  EXPECT_EQ(stored, envoy_dynamic_module_callback_http_get_filter_state_object(
                        &filter, {key_str.data(), key_str.size()}));

  // Missing key returns null.
  const std::string missing = "missing";
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_http_get_filter_state_object(
                         &filter, {missing.data(), missing.size()}));

  // A key holding a non-object (bytes) entry returns null.
  const std::string bytes_key = "bytes";
  const std::string bytes_value = "value";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_bytes(
      &filter, {bytes_key.data(), bytes_key.size()}, {bytes_value.data(), bytes_value.size()}));
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_http_get_filter_state_object(
                         &filter, {bytes_key.data(), bytes_key.size()}));
}

TEST(ABIImpl, filter_state_object_lifespans) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  stream_info.filter_state_ =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter.setDecoderFilterCallbacks(callbacks);

  for (auto life_span : {envoy_dynamic_module_type_filter_state_life_span_FilterChain,
                         envoy_dynamic_module_type_filter_state_life_span_Request,
                         envoy_dynamic_module_type_filter_state_life_span_Connection}) {
    const std::string key_str = "envoy.test.object." + std::to_string(life_span);
    auto* object = new int(life_span);
    EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_object(
        &filter, {key_str.data(), key_str.size()}, object, filterStateObjectDestructor, life_span));
    EXPECT_EQ(object, envoy_dynamic_module_callback_http_get_filter_state_object(
                          &filter, {key_str.data(), key_str.size()}));
  }
}

TEST(ABIImpl, filter_state_object_destructor_runs_once) {
  filter_state_object_destructor_calls = 0;
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  stream_info.filter_state_ =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter.setDecoderFilterCallbacks(callbacks);

  const std::string key_str = "envoy.test.object";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_object(
      &filter, {key_str.data(), key_str.size()}, new int(1), filterStateObjectDestructor,
      envoy_dynamic_module_type_filter_state_life_span_Connection));

  // Overwriting the key destroys the previous object exactly once.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_object(
      &filter, {key_str.data(), key_str.size()}, new int(2), filterStateObjectDestructor,
      envoy_dynamic_module_type_filter_state_life_span_Connection));
  EXPECT_EQ(1, filter_state_object_destructor_calls);

  // Destroying the filter state runs the destructor for the surviving object exactly once.
  stream_info.filter_state_.reset();
  EXPECT_EQ(2, filter_state_object_destructor_calls);
}

TEST(ABIImpl, filter_state_object_conflicting_life_span) {
  filter_state_object_destructor_calls = 0;
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  // Leaf filter state is at FilterChain (the production leaf), so Request and Connection resolve to
  // distinct parent levels and re-storing the same key at a different one is a genuine conflict.
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter.setDecoderFilterCallbacks(callbacks);

  const std::string key_str = "envoy.test.object";
  auto* first = new int(1);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_filter_state_object(
      &filter, {key_str.data(), key_str.size()}, first, filterStateObjectDestructor,
      envoy_dynamic_module_type_filter_state_life_span_Request));

  // Re-storing the same key at a different life_span does not store. The new object is freed, the
  // call reports failure, and the original entry is untouched.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_filter_state_object(
      &filter, {key_str.data(), key_str.size()}, new int(2), filterStateObjectDestructor,
      envoy_dynamic_module_type_filter_state_life_span_Connection));
  EXPECT_EQ(1, filter_state_object_destructor_calls);
  EXPECT_EQ(first, envoy_dynamic_module_callback_http_get_filter_state_object(
                       &filter, {key_str.data(), key_str.size()}));
}

TEST(ABIImpl, filter_state_object_no_filter_state) {
  filter_state_object_destructor_calls = 0;
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  // Null filter state: set frees the object and fails, get returns null; neither dereferences it.
  stream_info.filter_state_ = nullptr;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter.setDecoderFilterCallbacks(callbacks);

  const std::string key_str = "envoy.test.object";
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_filter_state_object(
      &filter, {key_str.data(), key_str.size()}, new int(1), filterStateObjectDestructor,
      envoy_dynamic_module_type_filter_state_life_span_Request));
  EXPECT_EQ(1, filter_state_object_destructor_calls);
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_http_get_filter_state_object(
                         &filter, {key_str.data(), key_str.size()}));
}

std::string
bufferVectorToString(const std::vector<envoy_dynamic_module_type_envoy_buffer>& buffer_vector) {
  std::string result;
  for (const auto& buffer : buffer_vector) {
    result.append(buffer.ptr, buffer.length);
  }
  return result;
}

TEST(ABIImpl, RequestBody) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  filter.setDecoderFilterCallbacks(callbacks);

  // Non existing buffer should return false.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_body_chunks(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody, nullptr));
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody),
            0);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody),
            0);
  EXPECT_FALSE(envoy_dynamic_module_callback_http_drain_body(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody, 0));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody, {nullptr, 0}));

  Buffer::OwnedImpl buffer;
  filter.current_request_body_ = &buffer;

  // Empty buffer should return size 0 and drain should return work without problems.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody),
            0);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody),
            0);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_drain_body(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody, 0));

  // Append data to the buffer.
  const std::string data = "foo";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody,
      {data.data(), data.size()}));
  EXPECT_EQ(buffer.toString(), data);

  // Get the data from the buffer.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody),
            1);
  auto result_buffer_vector = std::vector<envoy_dynamic_module_type_envoy_buffer>(1);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_body_chunks(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody,
      result_buffer_vector.data()));
  EXPECT_EQ(bufferVectorToString(result_buffer_vector), data);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody),
            3);

  // Add more data to the buffer.
  const std::string data2 = "bar";
  const std::string data3 = "baz";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody,
      {data2.data(), data2.size()}));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody,
      {data3.data(), data3.size()}));
  EXPECT_EQ(buffer.toString(), data + data2 + data3);

  // Check the data.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody),
            1);
  auto result_buffer_vector2 = std::vector<envoy_dynamic_module_type_envoy_buffer>(1);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_body_chunks(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody,
      result_buffer_vector2.data()));
  EXPECT_EQ(bufferVectorToString(result_buffer_vector2), data + data2 + data3);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody),
            9);

  // Drain the first 5 bytes.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_drain_body(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody, 5));

  // Check the data.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody),
            1);
  auto result_buffer_vector3 = std::vector<envoy_dynamic_module_type_envoy_buffer>(1);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_body_chunks(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody,
      result_buffer_vector3.data()));
  EXPECT_EQ(bufferVectorToString(result_buffer_vector3), "rbaz");
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody),
            4);

  // Clear up the current_request_body_ pointer.
  filter.current_request_body_ = nullptr;

  // Everything should return false again.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_body_chunks(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody, nullptr));
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody),
            0);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody),
            0);
  EXPECT_FALSE(envoy_dynamic_module_callback_http_drain_body(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody, 0));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedRequestBody, {nullptr, 0}));
}

TEST(ABIImpl, BufferedRequestBody) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  filter.setDecoderFilterCallbacks(callbacks);

  EXPECT_CALL(callbacks, decodingBuffer()).WillRepeatedly(testing::Return(nullptr));
  EXPECT_CALL(callbacks, modifyDecodingBuffer(_)).Times(testing::AnyNumber());
  EXPECT_CALL(callbacks, addDecodedData(_, _)).Times(testing::AnyNumber());

  // Non buffered buffer should return false.
  EXPECT_CALL(callbacks, decodingBuffer()).WillRepeatedly(testing::ReturnNull());
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_body_chunks(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody, nullptr));
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody),
            0);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody),
            0);
  EXPECT_FALSE(envoy_dynamic_module_callback_http_drain_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody, 0));

  // Append to buffered body always success.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody, {nullptr, 0}));

  Buffer::OwnedImpl buffer;
  EXPECT_CALL(callbacks, decodingBuffer()).WillRepeatedly(testing::Return(&buffer));
  EXPECT_CALL(callbacks, modifyDecodingBuffer(_))
      .WillRepeatedly(
          [&](std::function<void(Buffer::Instance&)> callback) -> void { callback(buffer); });
  EXPECT_CALL(callbacks, addDecodedData(_, true))
      .WillRepeatedly([&](Buffer::Instance& data, bool) -> void { buffer.add(data); });

  // Empty buffer should return size 0 and drain should return work without problems.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody),
            0);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody),
            0);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_drain_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody, 0));

  // Append data to the buffer.
  const std::string data = "foo";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody,
      {data.data(), data.size()}));
  EXPECT_EQ(buffer.toString(), data);

  // Check the data.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody),
            1);
  auto result_buffer_vector = std::vector<envoy_dynamic_module_type_envoy_buffer>(1);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_body_chunks(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody,
      result_buffer_vector.data()));
  EXPECT_EQ(bufferVectorToString(result_buffer_vector), data);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody),
            3);

  // Add more data to the buffer.
  const std::string data2 = "bar";
  const std::string data3 = "baz";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody,
      {data2.data(), data2.size()}));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody,
      {data3.data(), data3.size()}));
  EXPECT_EQ(buffer.toString(), data + data2 + data3);

  // Check the data.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody),
            1);
  auto result_buffer_vector2 = std::vector<envoy_dynamic_module_type_envoy_buffer>(1);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_body_chunks(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody,
      result_buffer_vector2.data()));
  EXPECT_EQ(bufferVectorToString(result_buffer_vector2), data + data2 + data3);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody),
            9);

  // Drain the first 5 bytes.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_drain_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody, 5));

  // Check the data.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody),
            1);
  auto result_buffer_vector3 = std::vector<envoy_dynamic_module_type_envoy_buffer>(1);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_body_chunks(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody,
      result_buffer_vector3.data()));
  EXPECT_EQ(bufferVectorToString(result_buffer_vector3), "rbaz");
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody),
            4);
}

TEST(ABIImpl, ResponseBody) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  Http::MockStreamEncoderFilterCallbacks callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  filter.setEncoderFilterCallbacks(callbacks);

  // Non existing buffer should return false.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_body_chunks(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody, nullptr));
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody),
            0);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody),
            0);
  EXPECT_FALSE(envoy_dynamic_module_callback_http_drain_body(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody, 0));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody, {nullptr, 0}));

  Buffer::OwnedImpl buffer;
  filter.current_response_body_ = &buffer;

  // Empty buffer should return size 0 and drain should return work without problems.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody),
            0);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody),
            0);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_drain_body(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody, 0));

  // Append data to the buffer.
  const std::string data = "foo";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody,
      {data.data(), data.size()}));
  EXPECT_EQ(buffer.toString(), data);

  // Check the data.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody),
            1);
  auto result_buffer_vector = std::vector<envoy_dynamic_module_type_envoy_buffer>(1);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_body_chunks(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody,
      result_buffer_vector.data()));
  EXPECT_EQ(bufferVectorToString(result_buffer_vector), data);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody),
            3);

  // Add more data to the buffer.
  const std::string data2 = "bar";
  const std::string data3 = "baz";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody,
      {data2.data(), data2.size()}));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody,
      {data3.data(), data3.size()}));
  EXPECT_EQ(buffer.toString(), data + data2 + data3);

  // Check the data.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody),
            1);
  auto result_buffer_vector2 = std::vector<envoy_dynamic_module_type_envoy_buffer>(1);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_body_chunks(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody,
      result_buffer_vector2.data()));
  EXPECT_EQ(bufferVectorToString(result_buffer_vector2), data + data2 + data3);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody),
            9);

  // Drain the first 5 bytes.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_drain_body(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody, 5));

  // Check the data.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody),
            1);
  auto result_buffer_vector3 = std::vector<envoy_dynamic_module_type_envoy_buffer>(1);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_body_chunks(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody,
      result_buffer_vector3.data()));
  EXPECT_EQ(bufferVectorToString(result_buffer_vector3), "rbaz");
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody),
            4);

  // Clear up the current_response_body_ pointer.
  filter.current_response_body_ = nullptr;

  // Everything should return false again.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_body_chunks(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody, nullptr));
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody),
            0);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody),
            0);
  EXPECT_FALSE(envoy_dynamic_module_callback_http_drain_body(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody, 0));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_ReceivedResponseBody, {nullptr, 0}));
}

TEST(ABIImpl, BufferedResponseBody) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  Http::MockStreamEncoderFilterCallbacks callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  filter.setEncoderFilterCallbacks(callbacks);

  EXPECT_CALL(callbacks, encodingBuffer()).WillRepeatedly(testing::Return(nullptr));
  EXPECT_CALL(callbacks, modifyEncodingBuffer(_)).Times(testing::AnyNumber());
  EXPECT_CALL(callbacks, addEncodedData(_, _)).Times(testing::AnyNumber());

  // Non existing buffer should return false.
  EXPECT_CALL(callbacks, encodingBuffer()).WillRepeatedly(testing::ReturnNull());
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_body_chunks(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody, nullptr));
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody),
            0);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody),
            0);
  EXPECT_FALSE(envoy_dynamic_module_callback_http_drain_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody, 0));

  // Append to buffered body always success.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody, {nullptr, 0}));

  Buffer::OwnedImpl buffer;
  EXPECT_CALL(callbacks, encodingBuffer()).WillRepeatedly(testing::Return(&buffer));
  EXPECT_CALL(callbacks, modifyEncodingBuffer(_))
      .WillRepeatedly(
          [&](std::function<void(Buffer::Instance&)> callback) -> void { callback(buffer); });
  EXPECT_CALL(callbacks, addEncodedData(_, true))
      .WillRepeatedly([&](Buffer::Instance& data, bool) -> void { buffer.add(data); });

  // Empty buffer should return size 0 and drain should return work without problems.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody),
            0);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody),
            0);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_drain_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody, 0));

  // Append data to the buffer.
  const std::string data = "foo";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody,
      {data.data(), data.size()}));
  EXPECT_EQ(buffer.toString(), data);

  // Get the data from the buffer.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody),
            1);
  auto result_buffer_vector = std::vector<envoy_dynamic_module_type_envoy_buffer>(1);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_body_chunks(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody,
      result_buffer_vector.data()));
  EXPECT_EQ(bufferVectorToString(result_buffer_vector), data);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody),
            3);

  // Add more data to the buffer.
  const std::string data2 = "bar";
  const std::string data3 = "baz";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody,
      {data2.data(), data2.size()}));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody,
      {data3.data(), data3.size()}));
  EXPECT_EQ(buffer.toString(), data + data2 + data3);

  // Check the data.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody),
            1);
  auto result_buffer_vector2 = std::vector<envoy_dynamic_module_type_envoy_buffer>(1);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody,
                result_buffer_vector2.data()),
            true);
  EXPECT_EQ(bufferVectorToString(result_buffer_vector2), data + data2 + data3);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody),
            9);

  // Drain the first 5 bytes.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_drain_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody, 5));

  // Check the data.
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody),
            1);
  auto result_buffer_vector3 = std::vector<envoy_dynamic_module_type_envoy_buffer>(1);
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody,
                result_buffer_vector3.data()),
            true);
  EXPECT_EQ(bufferVectorToString(result_buffer_vector3), "rbaz");
  EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(
                &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody),
            4);
}

// Adding an empty buffer creates the buffered body, and the filter manager then turns a header-only
// request or response into one with an empty body. So an empty append to a buffered body that does
// not exist yet must not add data, while a non-empty append still does.
TEST(ABIImpl, BufferedBodyEmptyAppendAddsNoBody) {
  Stats::TestUtil::TestStore stats_store;
  Stats::TestUtil::TestScope stats_scope{"", stats_store};
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto filter_config = std::make_shared<DynamicModuleHttpFilterConfig>(
      "some_name", "some_config", DefaultMetricsNamespace, nullptr, stats_scope, context);
  DynamicModuleHttpFilter filter{filter_config, stats_scope.symbolTable(), 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(decoder_callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(encoder_callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  filter.setDecoderFilterCallbacks(decoder_callbacks);
  filter.setEncoderFilterCallbacks(encoder_callbacks);
  EXPECT_CALL(decoder_callbacks, decodingBuffer()).WillRepeatedly(testing::ReturnNull());
  EXPECT_CALL(encoder_callbacks, encodingBuffer()).WillRepeatedly(testing::ReturnNull());

  const std::string empty;
  EXPECT_CALL(decoder_callbacks, addDecodedData(_, _)).Times(0);
  EXPECT_CALL(encoder_callbacks, addEncodedData(_, _)).Times(0);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody, {nullptr, 0}));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody,
      {empty.data(), empty.size()}));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody, {nullptr, 0}));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody,
      {empty.data(), empty.size()}));
  testing::Mock::VerifyAndClearExpectations(&decoder_callbacks);
  testing::Mock::VerifyAndClearExpectations(&encoder_callbacks);

  // An empty append to a body that is buffered already leaves it as it is.
  Buffer::OwnedImpl decoding_buffer("req");
  Buffer::OwnedImpl encoding_buffer("resp");
  EXPECT_CALL(decoder_callbacks, decodingBuffer())
      .WillRepeatedly(testing::Return(&decoding_buffer));
  EXPECT_CALL(encoder_callbacks, encodingBuffer())
      .WillRepeatedly(testing::Return(&encoding_buffer));
  EXPECT_CALL(decoder_callbacks, modifyDecodingBuffer(_)).Times(0);
  EXPECT_CALL(encoder_callbacks, modifyEncodingBuffer(_)).Times(0);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody, {nullptr, 0}));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody, {nullptr, 0}));
  EXPECT_EQ(decoding_buffer.toString(), "req");
  EXPECT_EQ(encoding_buffer.toString(), "resp");
  testing::Mock::VerifyAndClearExpectations(&decoder_callbacks);
  testing::Mock::VerifyAndClearExpectations(&encoder_callbacks);

  const std::string data = "foo";
  EXPECT_CALL(decoder_callbacks, decodingBuffer()).WillRepeatedly(testing::ReturnNull());
  EXPECT_CALL(encoder_callbacks, encodingBuffer()).WillRepeatedly(testing::ReturnNull());
  EXPECT_CALL(decoder_callbacks, addDecodedData(_, true))
      .WillOnce([&](Buffer::Instance& added, bool) { EXPECT_EQ(added.toString(), data); });
  EXPECT_CALL(encoder_callbacks, addEncodedData(_, true))
      .WillOnce([&](Buffer::Instance& added, bool) { EXPECT_EQ(added.toString(), data); });
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody,
      {data.data(), data.size()}));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody,
      {data.data(), data.size()}));

  // Once the stream completed it takes no body changes, so an empty append still fails.
  filter.onStreamComplete();
  EXPECT_FALSE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody, {nullptr, 0}));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody, {nullptr, 0}));
}

// With the runtime guard off, an empty append to a buffered body that does not exist yet still adds
// an empty buffer, as before the guard.
TEST(ABIImpl, BufferedBodyEmptyAppendWithTheGuardOff) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.dynamic_modules_skip_empty_buffered_append", "false"}});
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(decoder_callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(encoder_callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  filter.setDecoderFilterCallbacks(decoder_callbacks);
  filter.setEncoderFilterCallbacks(encoder_callbacks);
  EXPECT_CALL(decoder_callbacks, decodingBuffer()).WillRepeatedly(testing::ReturnNull());
  EXPECT_CALL(encoder_callbacks, encodingBuffer()).WillRepeatedly(testing::ReturnNull());

  EXPECT_CALL(decoder_callbacks, addDecodedData(_, true))
      .WillOnce([](Buffer::Instance& added, bool) { EXPECT_EQ(0, added.length()); });
  EXPECT_CALL(encoder_callbacks, addEncodedData(_, true))
      .WillOnce([](Buffer::Instance& added, bool) { EXPECT_EQ(0, added.length()); });
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedRequestBody, {nullptr, 0}));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      &filter, envoy_dynamic_module_type_http_body_type_BufferedResponseBody, {nullptr, 0}));
}

// destroy() clears the stream callbacks before it hands the in-module filter to the dispatcher, so
// every callback that needs them must be a no-op for the module hooks that still run in between.
TEST(ABIImpl, StreamCallbacksAfterTeardown) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};

  for (const auto body_type : {envoy_dynamic_module_type_http_body_type_BufferedRequestBody,
                               envoy_dynamic_module_type_http_body_type_BufferedResponseBody}) {
    EXPECT_FALSE(envoy_dynamic_module_callback_http_get_body_chunks(&filter, body_type, nullptr));
    EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_chunks_size(&filter, body_type), 0);
    EXPECT_EQ(envoy_dynamic_module_callback_http_get_body_size(&filter, body_type), 0);
    EXPECT_FALSE(envoy_dynamic_module_callback_http_drain_body(&filter, body_type, 0));
    EXPECT_FALSE(envoy_dynamic_module_callback_http_append_body(&filter, body_type, {nullptr, 0}));
  }

  // The current body pointers belong to the hook that set them, so they outlive the teardown and
  // can still be set here.
  Buffer::OwnedImpl body;
  filter.current_request_body_ = &body;
  filter.current_response_body_ = &body;
  EXPECT_FALSE(envoy_dynamic_module_callback_http_received_buffered_request_body(&filter));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_received_buffered_response_body(&filter));

  EXPECT_EQ(envoy_dynamic_module_callback_get_most_specific_route_config(&filter), nullptr);
}

TEST(ABIImpl, ClearRouteCache) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  filter.setDecoderFilterCallbacks(callbacks);
  Http::MockDownstreamStreamFilterCallbacks downstream_callbacks;
  EXPECT_CALL(downstream_callbacks, clearRouteCache());
  EXPECT_CALL(callbacks, downstreamCallbacks())
      .WillOnce(testing::Return(OptRef(downstream_callbacks)));
  envoy_dynamic_module_callback_http_clear_route_cache(&filter);
}

TEST(ABIImpl, ClearRouteCacheWithoutCallbacksNoop) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  envoy_dynamic_module_callback_http_clear_route_cache(&filter);
}

TEST(ABIImpl, GetAttributes) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter_without_callbacks{nullptr, symbol_table, 0};
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(stream_info, dynamicMetadata()).WillRepeatedly(testing::ReturnRef(metadata));
  filter.setDecoderFilterCallbacks(callbacks);
  EXPECT_CALL(stream_info, protocol()).WillRepeatedly(testing::Return(Http::Protocol::Http11));
  EXPECT_CALL(stream_info, upstreamInfo()).Times(testing::AtLeast(1));
  stream_info.upstream_info_->setUpstreamProtocol(Http::Protocol::Http2);
  EXPECT_CALL(stream_info, responseCode()).WillRepeatedly(testing::Return(200));
  StreamInfo::StreamIdProviderImpl id_provider("ffffffff-0012-0110-00ff-0c00400600ff");
  EXPECT_CALL(stream_info, getStreamIdProvider())
      .WillRepeatedly(testing::Return(makeOptRef<const StreamInfo::StreamIdProvider>(id_provider)));
  auto route = std::make_shared<NiceMock<Router::MockRoute>>();
  route->route_name_ = "test_route";
  stream_info.route_ = route;

  NiceMock<StreamInfo::MockStreamInfo> info;
  EXPECT_CALL(stream_info, downstreamAddressProvider())
      .WillRepeatedly(testing::ReturnPointee(info.downstream_connection_info_provider_));
  info.downstream_connection_info_provider_->setRemoteAddress(
      Envoy::Network::Utility::parseInternetAddressNoThrow("1.1.1.1", 1234, false));
  info.downstream_connection_info_provider_->setLocalAddress(
      Envoy::Network::Utility::parseInternetAddressNoThrow("127.0.0.2", 4321, false));

  envoy_dynamic_module_type_envoy_buffer result_buffer = {nullptr, 0};
  uint64_t result_number = 0;

  // envoy_dynamic_module_type_attribute_id_RequestPath with null headers map, should return false.
  EXPECT_CALL(callbacks, requestHeaders()).WillOnce(testing::Return(std::nullopt));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_RequestPath, &result_buffer));

  std::initializer_list<std::pair<std::string, std::string>> headers = {
      {":path", "/api/v1/action?param=value"},
      {":scheme", "https"},
      {":method", "GET"},
      {":authority", "example.org"},
      {"referer", "envoyproxy.io"},
      {"user-agent", "curl/7.54.1"}};
  Http::TestRequestHeaderMapImpl request_headers{headers};
  EXPECT_CALL(callbacks, requestHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<RequestHeaderMap>(request_headers)));

  // Unsupported attributes.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_get_attribute_int(
      &filter, envoy_dynamic_module_type_attribute_id_XdsListenerMetadata, &result_number));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_XdsListenerMetadata, &result_buffer));

  // Type mismatch.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_get_attribute_int(
      &filter, envoy_dynamic_module_type_attribute_id_SourceAddress, &result_number));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_SourcePort, &result_buffer));

  // envoy_dynamic_module_type_attribute_id_RequestProtocol
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_RequestProtocol, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "HTTP/1.1");

  // envoy_dynamic_module_type_attribute_id_UpstreamProtocol
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_UpstreamProtocol, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "HTTP/2");

  // envoy_dynamic_module_type_attribute_id_UpstreamAddress
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_UpstreamAddress, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "10.0.0.1:443");

  // envoy_dynamic_module_type_attribute_id_SourceAddress
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_SourceAddress, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "1.1.1.1:1234");

  // envoy_dynamic_module_type_attribute_id_DestinationAddress
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_DestinationAddress, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "127.0.0.2:4321");

  // envoy_dynamic_module_type_attribute_id_ConnectionRequestedServerName, empty SNI => not found.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_ConnectionRequestedServerName,
      &result_buffer));
  info.downstream_connection_info_provider_->setRequestedServerName("example.com");
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_ConnectionRequestedServerName,
      &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "example.com");

  // envoy_dynamic_module_type_attribute_id_RequestId
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_RequestId, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length),
            "ffffffff-0012-0110-00ff-0c00400600ff");

  // envoy_dynamic_module_type_attribute_id_XdsRouteName
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_XdsRouteName, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "test_route");

  // envoy_dynamic_module_type_attribute_id_RequestPath
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_RequestPath, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "/api/v1/action?param=value");

  // envoy_dynamic_module_type_attribute_id_RequestHost
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_RequestHost, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "example.org");

  // envoy_dynamic_module_type_attribute_id_RequestMethod
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_RequestMethod, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "GET");

  // envoy_dynamic_module_type_attribute_id_RequestScheme
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_RequestScheme, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "https");

  // envoy_dynamic_module_type_attribute_id_RequestUserAgent
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_RequestUserAgent, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "curl/7.54.1");

  // envoy_dynamic_module_type_attribute_id_RequestReferer
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_RequestReferer, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "envoyproxy.io");

  // envoy_dynamic_module_type_attribute_id_RequestQuery
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_RequestQuery, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "param=value");

  // envoy_dynamic_module_type_attribute_id_RequestUrlPath
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_RequestUrlPath, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "/api/v1/action");

  // test again without query params for envoy_dynamic_module_type_attribute_id_RequestUrlPath
  request_headers.setPath("/api/v1/action");
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_RequestUrlPath, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "/api/v1/action");

  // empty connection, should return false
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter_without_callbacks, envoy_dynamic_module_type_attribute_id_ConnectionTlsVersion,
      &result_buffer));

  EXPECT_CALL(callbacks, connection()).WillRepeatedly(testing::Return(std::nullopt));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_ConnectionUriSanPeerCertificate,
      &result_buffer));

  // tests for TLS connection attributes
  const Network::MockConnection connection;
  EXPECT_CALL(callbacks, connection())
      .WillRepeatedly(
          testing::Return(makeOptRef(dynamic_cast<const Network::Connection&>(connection))));
  EXPECT_CALL(connection, ssl()).WillRepeatedly(testing::Return(nullptr));
  // no TLS, should return false
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_ConnectionTlsVersion, &result_buffer));

  // mock TLS and its attributes
  auto ssl = std::make_shared<Ssl::MockConnectionInfo>();
  EXPECT_CALL(connection, ssl()).WillRepeatedly(testing::Return(ssl));
  const std::string tls_version = "TLSv1.2";
  EXPECT_CALL(*ssl, tlsVersion()).WillRepeatedly(testing::ReturnRef(tls_version));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_ConnectionTlsVersion, &result_buffer));
  EXPECT_EQ(result_buffer.length, tls_version.size());
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), tls_version);

  const std::string digest = "sha256_digest";
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillRepeatedly(testing::ReturnRef(digest));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_ConnectionSha256PeerCertificateDigest,
      &result_buffer));
  EXPECT_EQ(result_buffer.length, digest.size());
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), digest);

  const std::string subject_cert = "subject_cert";
  EXPECT_CALL(*ssl, subjectLocalCertificate()).WillRepeatedly(testing::ReturnRef(subject_cert));
  EXPECT_CALL(*ssl, subjectPeerCertificate()).WillRepeatedly(testing::ReturnRef(subject_cert));

  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_ConnectionSubjectLocalCertificate,
      &result_buffer));
  EXPECT_EQ(result_buffer.length, subject_cert.size());
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), subject_cert);

  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_ConnectionSubjectPeerCertificate,
      &result_buffer));
  EXPECT_EQ(result_buffer.length, subject_cert.size());
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), subject_cert);

  // test returning the first entry when there are multiple SANs
  const std::vector<std::string> sans_empty;
  EXPECT_CALL(*ssl, dnsSansLocalCertificate()).WillOnce(testing::Return(sans_empty));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_ConnectionDnsSanLocalCertificate,
      &result_buffer));

  const std::vector<std::string> sans = {"alt_name1", "alt_name2"};
  EXPECT_CALL(*ssl, dnsSansLocalCertificate()).WillRepeatedly(testing::Return(sans));
  EXPECT_CALL(*ssl, dnsSansPeerCertificate()).WillRepeatedly(testing::Return(sans));
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillRepeatedly(testing::Return(sans));
  EXPECT_CALL(*ssl, uriSanPeerCertificate()).WillRepeatedly(testing::Return(sans));

  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_ConnectionDnsSanLocalCertificate,
      &result_buffer));
  EXPECT_EQ(result_buffer.length, sans[0].size());
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), sans[0]);

  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_ConnectionDnsSanPeerCertificate,
      &result_buffer));
  EXPECT_EQ(result_buffer.length, sans[0].size());
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), sans[0]);

  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_ConnectionUriSanLocalCertificate,
      &result_buffer));
  EXPECT_EQ(result_buffer.length, sans[0].size());
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), sans[0]);

  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_ConnectionUriSanPeerCertificate,
      &result_buffer));
  EXPECT_EQ(result_buffer.length, sans[0].size());
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), sans[0]);

  // envoy_dynamic_module_type_attribute_id_ResponseCode
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_get_attribute_int(
      &filter_without_callbacks, envoy_dynamic_module_type_attribute_id_ResponseCode,
      &result_number));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_int(
      &filter, envoy_dynamic_module_type_attribute_id_ResponseCode, &result_number));
  EXPECT_EQ(result_number, 200);

  // envoy_dynamic_module_type_attribute_id_ResponseFlags
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_get_attribute_int(
      &filter_without_callbacks, envoy_dynamic_module_type_attribute_id_ResponseFlags,
      &result_number));
  // NoHealthyUpstream (bit 1) and DnsResolutionFailed (bit 26).
  const uint64_t response_flags = (1ULL << 1) | (1ULL << 26);
  EXPECT_CALL(stream_info, legacyResponseFlags()).WillRepeatedly(testing::Return(response_flags));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_int(
      &filter, envoy_dynamic_module_type_attribute_id_ResponseFlags, &result_number));
  EXPECT_EQ(result_number, response_flags);

  // envoy_dynamic_module_type_attribute_id_UpstreamPort
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_int(
      &filter, envoy_dynamic_module_type_attribute_id_UpstreamPort, &result_number));
  EXPECT_EQ(result_number, 443);

  // envoy_dynamic_module_type_attribute_id_SourcePort
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_int(
      &filter, envoy_dynamic_module_type_attribute_id_SourcePort, &result_number));
  EXPECT_EQ(result_number, 1234);

  // envoy_dynamic_module_type_attribute_id_DestinationPort
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_int(
      &filter, envoy_dynamic_module_type_attribute_id_DestinationPort, &result_number));
  EXPECT_EQ(result_number, 4321);

  // envoy_dynamic_module_type_attribute_id_ConnectionId
  EXPECT_CALL(connection, id()).WillRepeatedly(testing::Return(8386));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_int(
      &filter, envoy_dynamic_module_type_attribute_id_ConnectionId, &result_number));
  EXPECT_EQ(result_number, 8386);

  // envoy_dynamic_module_type_attribute_id_UpstreamRequestAttemptCount
  EXPECT_CALL(stream_info, attemptCount()).WillRepeatedly(testing::Return(3));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_int(
      &filter, envoy_dynamic_module_type_attribute_id_UpstreamRequestAttemptCount, &result_number));
  EXPECT_EQ(result_number, 3);
}

TEST(ABIImpl, GetAttributesMissingAndNonIpAddresses) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(callbacks, connection()).WillRepeatedly(testing::Return(std::nullopt));
  filter.setDecoderFilterCallbacks(callbacks);

  envoy_dynamic_module_type_envoy_buffer string_result{};
  uint64_t int_result = 0;
  stream_info.downstream_connection_info_provider_->setRemoteAddress(nullptr);
  stream_info.downstream_connection_info_provider_->setLocalAddress(nullptr);
  for (const auto id : {envoy_dynamic_module_type_attribute_id_SourceAddress,
                        envoy_dynamic_module_type_attribute_id_DestinationAddress}) {
    EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_get_attribute_string(&filter, id,
                                                                                &string_result));
  }
  for (const auto id : {envoy_dynamic_module_type_attribute_id_SourcePort,
                        envoy_dynamic_module_type_attribute_id_DestinationPort,
                        envoy_dynamic_module_type_attribute_id_ConnectionId}) {
    EXPECT_FALSE(
        envoy_dynamic_module_callback_http_filter_get_attribute_int(&filter, id, &int_result));
  }

  auto pipe_or_error = Network::Address::PipeInstance::create("dynamic-module-attribute-test");
  ASSERT_TRUE(pipe_or_error.ok());
  Network::Address::InstanceConstSharedPtr pipe_address(std::move(pipe_or_error).value());
  stream_info.downstream_connection_info_provider_->setRemoteAddress(pipe_address);
  stream_info.downstream_connection_info_provider_->setLocalAddress(pipe_address);
  for (const auto id : {envoy_dynamic_module_type_attribute_id_SourceAddress,
                        envoy_dynamic_module_type_attribute_id_DestinationAddress}) {
    EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(&filter, id,
                                                                               &string_result));
    EXPECT_EQ("dynamic-module-attribute-test",
              absl::string_view(string_result.ptr, string_result.length));
  }
  for (const auto id : {envoy_dynamic_module_type_attribute_id_SourcePort,
                        envoy_dynamic_module_type_attribute_id_DestinationPort}) {
    EXPECT_FALSE(
        envoy_dynamic_module_callback_http_filter_get_attribute_int(&filter, id, &int_result));
  }
}

// The TLS connection string attributes this test empties, as on a connection whose peer sent no
// certificate and that holds no local certificate.
constexpr envoy_dynamic_module_type_attribute_id SslAttributesThatCanBeEmpty[] = {
    envoy_dynamic_module_type_attribute_id_ConnectionSubjectPeerCertificate,
    envoy_dynamic_module_type_attribute_id_ConnectionSha256PeerCertificateDigest,
    envoy_dynamic_module_type_attribute_id_ConnectionSubjectLocalCertificate,
    envoy_dynamic_module_type_attribute_id_ConnectionTlsVersion,
};

// Reads TLS connection string attributes through an HTTP filter whose downstream connection is
// TLS, and through the shared context accessor that the other dynamic module categories call over
// the same connection. Every attribute of SslAttributesThatCanBeEmpty is empty unless a test sets
// it.
class EmptySslAttributeTest : public testing::Test {
public:
  EmptySslAttributeTest() {
    EXPECT_CALL(callbacks_, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info_));
    EXPECT_CALL(callbacks_, connection())
        .WillRepeatedly(
            testing::Return(makeOptRef(dynamic_cast<const Network::Connection&>(connection_))));
    EXPECT_CALL(connection_, ssl()).WillRepeatedly(testing::Return(ssl_));
    stream_info_.downstream_connection_info_provider_->setSslConnection(ssl_);
    EXPECT_CALL(*ssl_, subjectPeerCertificate()).WillRepeatedly(testing::ReturnRef(empty_));
    EXPECT_CALL(*ssl_, sha256PeerCertificateDigest()).WillRepeatedly(testing::ReturnRef(empty_));
    EXPECT_CALL(*ssl_, subjectLocalCertificate()).WillRepeatedly(testing::ReturnRef(empty_));
    EXPECT_CALL(*ssl_, tlsVersion()).WillRepeatedly(testing::ReturnRef(empty_));
    filter_.setDecoderFilterCallbacks(callbacks_);
  }

  bool httpAttribute(envoy_dynamic_module_type_attribute_id id,
                     envoy_dynamic_module_type_envoy_buffer& result) {
    return envoy_dynamic_module_callback_http_filter_get_attribute_string(&filter_, id, &result);
  }

  bool sharedAttribute(envoy_dynamic_module_type_attribute_id id,
                       envoy_dynamic_module_type_envoy_buffer& result) {
    return ContextAccessor::getAttributeString(stream_info_, id, &result);
  }

  Stats::SymbolTableImpl symbol_table_;
  DynamicModuleHttpFilter filter_{nullptr, symbol_table_, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks_;
  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
  const NiceMock<Network::MockConnection> connection_;
  std::shared_ptr<Ssl::MockConnectionInfo> ssl_{std::make_shared<Ssl::MockConnectionInfo>()};
  const std::string empty_;
};

// An empty TLS connection string attribute reads as absent, as the shared context accessor reads
// it for the network, listener, access logger and other categories.
TEST_F(EmptySslAttributeTest, EmptyValueReadsAsAbsent) {
  for (const auto id : SslAttributesThatCanBeEmpty) {
    SCOPED_TRACE(id);
    envoy_dynamic_module_type_envoy_buffer http_result{};
    envoy_dynamic_module_type_envoy_buffer shared_result{};
    EXPECT_FALSE(httpAttribute(id, http_result));
    EXPECT_FALSE(sharedAttribute(id, shared_result));
  }
}

// A non-empty TLS connection string attribute reads as present with its value on both paths, so
// the fixture's connection is one the shared context accessor reads.
TEST_F(EmptySslAttributeTest, NonEmptyValueReadsAsPresent) {
  const std::string subject = "CN=client";
  EXPECT_CALL(*ssl_, subjectPeerCertificate()).WillRepeatedly(testing::ReturnRef(subject));
  envoy_dynamic_module_type_envoy_buffer http_result{};
  envoy_dynamic_module_type_envoy_buffer shared_result{};
  ASSERT_TRUE(httpAttribute(envoy_dynamic_module_type_attribute_id_ConnectionSubjectPeerCertificate,
                            http_result));
  ASSERT_TRUE(sharedAttribute(
      envoy_dynamic_module_type_attribute_id_ConnectionSubjectPeerCertificate, shared_result));
  EXPECT_EQ(subject, absl::string_view(http_result.ptr, http_result.length));
  EXPECT_EQ(subject, absl::string_view(shared_result.ptr, shared_result.length));
}

// With the runtime guard off, an empty TLS connection string attribute reads as present with an
// empty value, as before the guard.
TEST_F(EmptySslAttributeTest, EmptyValueReadsAsPresentWithTheGuardOff) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.dynamic_modules_http_empty_ssl_attribute_absent", "false"}});
  const std::string sentinel = "unwritten";
  for (const auto id : SslAttributesThatCanBeEmpty) {
    SCOPED_TRACE(id);
    // A result the callback did not write would keep the sentinel's length.
    envoy_dynamic_module_type_envoy_buffer result{sentinel.data(), sentinel.size()};
    EXPECT_TRUE(httpAttribute(id, result));
    EXPECT_EQ(result.length, 0u);
  }
}

// When the request header map is present but a typed header is absent, the attribute must be
// reported as unset rather than an empty string.
TEST(ABIImpl, GetAttributesAbsentTypedHeaders) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  filter.setDecoderFilterCallbacks(callbacks);

  std::initializer_list<std::pair<std::string, std::string>> headers = {{":path", "/only/path"}};
  Http::TestRequestHeaderMapImpl request_headers{headers};
  EXPECT_CALL(callbacks, requestHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<RequestHeaderMap>(request_headers)));

  envoy_dynamic_module_type_envoy_buffer result_buffer = {nullptr, 0};

  // The present header is still returned.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_RequestPath, &result_buffer));
  EXPECT_EQ(std::string(result_buffer.ptr, result_buffer.length), "/only/path");

  // The absent typed headers return false rather than an empty string.
  for (const auto attribute_id : {envoy_dynamic_module_type_attribute_id_RequestHost,
                                  envoy_dynamic_module_type_attribute_id_RequestMethod,
                                  envoy_dynamic_module_type_attribute_id_RequestScheme,
                                  envoy_dynamic_module_type_attribute_id_RequestUserAgent}) {
    EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
        &filter, attribute_id, &result_buffer));
  }

  // Referer uses the custom-header lookup path and is also absent here.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_get_attribute_string(
      &filter, envoy_dynamic_module_type_attribute_id_RequestReferer, &result_buffer));
}

TEST(ABIImpl, GetHttpSizeAndGrpcStatusAttributes) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  filter.setDecoderFilterCallbacks(decoder_callbacks);
  filter.setEncoderFilterCallbacks(encoder_callbacks);
  EXPECT_CALL(decoder_callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));

  Http::TestRequestHeaderMapImpl request_headers{{"content-length", "41"}};
  Http::TestRequestTrailerMapImpl request_trailers{{"x-request-trailer", "value"}};
  Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  Http::TestResponseTrailerMapImpl response_trailers{{"grpc-status", "0"}};
  EXPECT_CALL(decoder_callbacks, requestHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<RequestHeaderMap>(request_headers)));
  EXPECT_CALL(decoder_callbacks, requestTrailers())
      .WillRepeatedly(testing::Return(makeOptRef<RequestTrailerMap>(request_trailers)));
  EXPECT_CALL(encoder_callbacks, responseHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<ResponseHeaderMap>(response_headers)));
  EXPECT_CALL(encoder_callbacks, responseTrailers())
      .WillRepeatedly(testing::Return(makeOptRef<ResponseTrailerMap>(response_trailers)));
  stream_info.bytes_received_ = 37;
  stream_info.bytes_sent_ = 43;

  uint64_t result = 1;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_int(
      &filter, envoy_dynamic_module_type_attribute_id_RequestSize, &result));
  EXPECT_EQ(37, result);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_int(
      &filter, envoy_dynamic_module_type_attribute_id_RequestTotalSize, &result));
  EXPECT_EQ(37 + request_headers.byteSize() + request_trailers.byteSize(), result);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_int(
      &filter, envoy_dynamic_module_type_attribute_id_ResponseTotalSize, &result));
  EXPECT_EQ(43 + response_headers.byteSize() + response_trailers.byteSize(), result);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_int(
      &filter, envoy_dynamic_module_type_attribute_id_ResponseGrpcStatus, &result));
  EXPECT_EQ(0, result);
}

TEST(ABIImpl, GetHttpSizeAttributesWithoutHeaderMaps) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  filter.setDecoderFilterCallbacks(callbacks);
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  stream_info.bytes_received_ = 37;
  stream_info.bytes_sent_ = 43;

  uint64_t result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_int(
      &filter, envoy_dynamic_module_type_attribute_id_RequestSize, &result));
  EXPECT_EQ(37, result);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_int(
      &filter, envoy_dynamic_module_type_attribute_id_RequestTotalSize, &result));
  EXPECT_EQ(37, result);
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_get_attribute_int(
      &filter, envoy_dynamic_module_type_attribute_id_ResponseTotalSize, &result));
  EXPECT_EQ(43, result);
}

TEST_F(DynamicModuleHttpFilterTest, GetTimingInfo) {
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  stream_info.start_time_monotonic_ = MonotonicTime(std::chrono::seconds(1));
  stream_info.start_time_ = SystemTime(std::chrono::seconds(10));
  stream_info.end_time_ = std::chrono::nanoseconds(5'000'000);
  stream_info.downstream_timing_.downstream_connection_begin_ =
      stream_info.start_time_monotonic_ - std::chrono::milliseconds(4);
  stream_info.downstream_timing_.downstream_handshake_start_ =
      stream_info.start_time_monotonic_ - std::chrono::milliseconds(3);
  stream_info.downstream_timing_.downstream_handshake_complete_ =
      stream_info.start_time_monotonic_ - std::chrono::milliseconds(2);
  stream_info.downstream_timing_.last_downstream_header_rx_byte_received_ =
      stream_info.start_time_monotonic_ + std::chrono::microseconds(500);
  stream_info.downstream_timing_.last_downstream_rx_byte_received_ =
      stream_info.start_time_monotonic_ + std::chrono::milliseconds(1);
  stream_info.downstream_timing_.first_downstream_tx_byte_sent_ =
      stream_info.start_time_monotonic_ + std::chrono::milliseconds(2);
  stream_info.downstream_timing_.last_downstream_tx_byte_sent_ =
      stream_info.start_time_monotonic_ + std::chrono::milliseconds(3);
  stream_info.downstream_timing_.last_downstream_ack_received_ =
      stream_info.start_time_monotonic_ + std::chrono::milliseconds(4);
  stream_info.downstream_timing_.downstream_connection_end_ =
      stream_info.start_time_monotonic_ + std::chrono::milliseconds(5);

  auto* upstream_info =
      dynamic_cast<NiceMock<StreamInfo::MockUpstreamInfo>*>(stream_info.upstream_info_.get());
  ASSERT_NE(upstream_info, nullptr);
  upstream_info->upstream_timing_.first_upstream_tx_byte_sent_ =
      stream_info.start_time_monotonic_ + std::chrono::milliseconds(4);
  upstream_info->upstream_timing_.last_upstream_tx_byte_sent_ =
      stream_info.start_time_monotonic_ + std::chrono::milliseconds(5);
  upstream_info->upstream_timing_.first_upstream_rx_byte_received_ =
      stream_info.start_time_monotonic_ + std::chrono::milliseconds(6);
  upstream_info->upstream_timing_.last_upstream_rx_byte_received_ =
      stream_info.start_time_monotonic_ + std::chrono::milliseconds(7);
  upstream_info->upstream_timing_.upstream_connect_start_ =
      stream_info.start_time_monotonic_ + std::chrono::milliseconds(1);
  upstream_info->upstream_timing_.upstream_connect_complete_ =
      stream_info.start_time_monotonic_ + std::chrono::milliseconds(2);
  upstream_info->upstream_timing_.upstream_handshake_complete_ =
      stream_info.start_time_monotonic_ + std::chrono::milliseconds(3);
  upstream_info->upstream_timing_.first_upstream_rx_body_byte_received_ =
      stream_info.start_time_monotonic_ + std::chrono::microseconds(6'500);
  EXPECT_CALL(decoder_callbacks_, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));

  envoy_dynamic_module_type_timing_info_v2 timing;
  envoy_dynamic_module_callback_http_get_timing_info(filter_.get(), &timing);

  EXPECT_EQ(10'000'000'000, timing.start_time_unix_ns);
  EXPECT_EQ(5'000'000, timing.request_complete_duration_ns);
  EXPECT_EQ(4'000'000, timing.first_upstream_tx_byte_sent_ns);
  EXPECT_EQ(5'000'000, timing.last_upstream_tx_byte_sent_ns);
  EXPECT_EQ(6'000'000, timing.first_upstream_rx_byte_received_ns);
  EXPECT_EQ(7'000'000, timing.last_upstream_rx_byte_received_ns);
  EXPECT_EQ(2'000'000, timing.first_downstream_tx_byte_sent_ns);
  EXPECT_EQ(3'000'000, timing.last_downstream_tx_byte_sent_ns);
  EXPECT_EQ(-4'000'000, timing.downstream_connection_begin_ns);
  EXPECT_EQ(-3'000'000, timing.downstream_handshake_start_ns);
  EXPECT_EQ(-2'000'000, timing.downstream_handshake_complete_ns);
  EXPECT_EQ(500'000, timing.last_downstream_header_rx_byte_received_ns);
  EXPECT_EQ(1'000'000, timing.last_downstream_rx_byte_received_ns);
  EXPECT_EQ(1'000'000, timing.upstream_connect_start_ns);
  EXPECT_EQ(2'000'000, timing.upstream_connect_complete_ns);
  EXPECT_EQ(3'000'000, timing.upstream_handshake_complete_ns);
  EXPECT_EQ(6'500'000, timing.first_upstream_rx_body_byte_received_ns);
  EXPECT_EQ(4'000'000, timing.last_downstream_ack_received_ns);
  EXPECT_EQ(5'000'000, timing.downstream_connection_end_ns);
  EXPECT_TRUE(timing.has_start_time);
  EXPECT_TRUE(timing.has_downstream_connection_begin);
  EXPECT_TRUE(timing.has_downstream_handshake_start);
  EXPECT_TRUE(timing.has_downstream_handshake_complete);
  EXPECT_TRUE(timing.has_last_downstream_header_rx_byte_received);
  EXPECT_TRUE(timing.has_last_downstream_rx_byte_received);
  EXPECT_TRUE(timing.has_upstream_connect_start);
  EXPECT_TRUE(timing.has_upstream_connect_complete);
  EXPECT_TRUE(timing.has_upstream_handshake_complete);
  EXPECT_TRUE(timing.has_first_upstream_tx_byte_sent);
  EXPECT_TRUE(timing.has_last_upstream_tx_byte_sent);
  EXPECT_TRUE(timing.has_first_upstream_rx_byte_received);
  EXPECT_TRUE(timing.has_first_upstream_rx_body_byte_received);
  EXPECT_TRUE(timing.has_last_upstream_rx_byte_received);
  EXPECT_TRUE(timing.has_first_downstream_tx_byte_sent);
  EXPECT_TRUE(timing.has_last_downstream_tx_byte_sent);
  EXPECT_TRUE(timing.has_last_downstream_ack_received);
  EXPECT_TRUE(timing.has_request_complete);
  EXPECT_TRUE(timing.has_downstream_connection_end);
}

TEST_F(DynamicModuleHttpFilterTest, GetTimingInfoWithPreRequestMarkersAtMinusOneNanosecond) {
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  stream_info.start_time_monotonic_ = MonotonicTime(std::chrono::seconds(1));
  const MonotonicTime marker = stream_info.start_time_monotonic_ - std::chrono::nanoseconds(1);
  stream_info.downstream_timing_.downstream_connection_begin_ = marker;
  stream_info.downstream_timing_.downstream_handshake_start_ = marker;
  stream_info.downstream_timing_.downstream_handshake_complete_ = marker;
  auto* upstream_info =
      dynamic_cast<NiceMock<StreamInfo::MockUpstreamInfo>*>(stream_info.upstream_info_.get());
  ASSERT_NE(upstream_info, nullptr);
  upstream_info->upstream_timing_.upstream_connect_start_ = marker;
  upstream_info->upstream_timing_.upstream_connect_complete_ = marker;
  upstream_info->upstream_timing_.upstream_handshake_complete_ = marker;
  EXPECT_CALL(decoder_callbacks_, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));

  envoy_dynamic_module_type_timing_info_v2 timing;
  envoy_dynamic_module_callback_http_get_timing_info(filter_.get(), &timing);

  EXPECT_EQ(-1, timing.downstream_connection_begin_ns);
  EXPECT_EQ(-1, timing.downstream_handshake_start_ns);
  EXPECT_EQ(-1, timing.downstream_handshake_complete_ns);
  EXPECT_EQ(-1, timing.upstream_connect_start_ns);
  EXPECT_EQ(-1, timing.upstream_connect_complete_ns);
  EXPECT_EQ(-1, timing.upstream_handshake_complete_ns);
  EXPECT_TRUE(timing.has_downstream_connection_begin);
  EXPECT_TRUE(timing.has_downstream_handshake_start);
  EXPECT_TRUE(timing.has_downstream_handshake_complete);
  EXPECT_TRUE(timing.has_upstream_connect_start);
  EXPECT_TRUE(timing.has_upstream_connect_complete);
  EXPECT_TRUE(timing.has_upstream_handshake_complete);
}

TEST_F(DynamicModuleHttpFilterTest, GetTimingInfoWithHeaderOnlyRequestAtStart) {
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  stream_info.downstream_timing_.last_downstream_header_rx_byte_received_ =
      stream_info.start_time_monotonic_;
  stream_info.downstream_timing_.last_downstream_rx_byte_received_ =
      stream_info.start_time_monotonic_;
  EXPECT_CALL(decoder_callbacks_, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));

  envoy_dynamic_module_type_timing_info_v2 timing;
  envoy_dynamic_module_callback_http_get_timing_info(filter_.get(), &timing);

  EXPECT_EQ(0, timing.last_downstream_header_rx_byte_received_ns);
  EXPECT_EQ(0, timing.last_downstream_rx_byte_received_ns);
  EXPECT_TRUE(timing.has_last_downstream_header_rx_byte_received);
  EXPECT_TRUE(timing.has_last_downstream_rx_byte_received);
}

TEST_F(DynamicModuleHttpFilterTest, GetTimingInfoWithMissingMarkers) {
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(decoder_callbacks_, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));

  envoy_dynamic_module_type_timing_info_v2 timing;
  envoy_dynamic_module_callback_http_get_timing_info(filter_.get(), &timing);

  EXPECT_EQ(-1, timing.request_complete_duration_ns);
  EXPECT_EQ(-1, timing.first_upstream_tx_byte_sent_ns);
  EXPECT_EQ(-1, timing.last_upstream_tx_byte_sent_ns);
  EXPECT_EQ(-1, timing.first_upstream_rx_byte_received_ns);
  EXPECT_EQ(-1, timing.last_upstream_rx_byte_received_ns);
  EXPECT_EQ(-1, timing.first_downstream_tx_byte_sent_ns);
  EXPECT_EQ(-1, timing.last_downstream_tx_byte_sent_ns);
  EXPECT_EQ(-1, timing.downstream_connection_begin_ns);
  EXPECT_EQ(-1, timing.downstream_handshake_start_ns);
  EXPECT_EQ(-1, timing.downstream_handshake_complete_ns);
  EXPECT_EQ(-1, timing.last_downstream_header_rx_byte_received_ns);
  EXPECT_EQ(-1, timing.last_downstream_rx_byte_received_ns);
  EXPECT_EQ(-1, timing.upstream_connect_start_ns);
  EXPECT_EQ(-1, timing.upstream_connect_complete_ns);
  EXPECT_EQ(-1, timing.upstream_handshake_complete_ns);
  EXPECT_EQ(-1, timing.first_upstream_rx_body_byte_received_ns);
  EXPECT_EQ(-1, timing.last_downstream_ack_received_ns);
  EXPECT_EQ(-1, timing.downstream_connection_end_ns);
  EXPECT_TRUE(timing.has_start_time);
  EXPECT_FALSE(timing.has_downstream_connection_begin);
  EXPECT_FALSE(timing.has_downstream_handshake_start);
  EXPECT_FALSE(timing.has_downstream_handshake_complete);
  EXPECT_FALSE(timing.has_last_downstream_header_rx_byte_received);
  EXPECT_FALSE(timing.has_last_downstream_rx_byte_received);
  EXPECT_FALSE(timing.has_upstream_connect_start);
  EXPECT_FALSE(timing.has_upstream_connect_complete);
  EXPECT_FALSE(timing.has_upstream_handshake_complete);
  EXPECT_FALSE(timing.has_first_upstream_tx_byte_sent);
  EXPECT_FALSE(timing.has_last_upstream_tx_byte_sent);
  EXPECT_FALSE(timing.has_first_upstream_rx_byte_received);
  EXPECT_FALSE(timing.has_first_upstream_rx_body_byte_received);
  EXPECT_FALSE(timing.has_last_upstream_rx_byte_received);
  EXPECT_FALSE(timing.has_first_downstream_tx_byte_sent);
  EXPECT_FALSE(timing.has_last_downstream_tx_byte_sent);
  EXPECT_FALSE(timing.has_last_downstream_ack_received);
  EXPECT_FALSE(timing.has_request_complete);
  EXPECT_FALSE(timing.has_downstream_connection_end);
}

TEST_F(DynamicModuleHttpFilterTest, GetTimingInfoNoCallbacks) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter(nullptr, symbol_table, 0);

  envoy_dynamic_module_type_timing_info_v2 timing;
  envoy_dynamic_module_callback_http_get_timing_info(&filter, &timing);

  EXPECT_EQ(-1, timing.start_time_unix_ns);
  EXPECT_EQ(-1, timing.request_complete_duration_ns);
  EXPECT_EQ(-1, timing.first_upstream_tx_byte_sent_ns);
  EXPECT_EQ(-1, timing.last_upstream_tx_byte_sent_ns);
  EXPECT_EQ(-1, timing.first_upstream_rx_byte_received_ns);
  EXPECT_EQ(-1, timing.last_upstream_rx_byte_received_ns);
  EXPECT_EQ(-1, timing.first_downstream_tx_byte_sent_ns);
  EXPECT_EQ(-1, timing.last_downstream_tx_byte_sent_ns);
  EXPECT_EQ(-1, timing.downstream_connection_begin_ns);
  EXPECT_EQ(-1, timing.downstream_handshake_start_ns);
  EXPECT_EQ(-1, timing.downstream_handshake_complete_ns);
  EXPECT_EQ(-1, timing.last_downstream_header_rx_byte_received_ns);
  EXPECT_EQ(-1, timing.last_downstream_rx_byte_received_ns);
  EXPECT_EQ(-1, timing.upstream_connect_start_ns);
  EXPECT_EQ(-1, timing.upstream_connect_complete_ns);
  EXPECT_EQ(-1, timing.upstream_handshake_complete_ns);
  EXPECT_EQ(-1, timing.first_upstream_rx_body_byte_received_ns);
  EXPECT_EQ(-1, timing.last_downstream_ack_received_ns);
  EXPECT_EQ(-1, timing.downstream_connection_end_ns);
  EXPECT_FALSE(timing.has_start_time);
  EXPECT_FALSE(timing.has_downstream_connection_begin);
  EXPECT_FALSE(timing.has_downstream_handshake_start);
  EXPECT_FALSE(timing.has_downstream_handshake_complete);
  EXPECT_FALSE(timing.has_last_downstream_header_rx_byte_received);
  EXPECT_FALSE(timing.has_last_downstream_rx_byte_received);
  EXPECT_FALSE(timing.has_upstream_connect_start);
  EXPECT_FALSE(timing.has_upstream_connect_complete);
  EXPECT_FALSE(timing.has_upstream_handshake_complete);
  EXPECT_FALSE(timing.has_first_upstream_tx_byte_sent);
  EXPECT_FALSE(timing.has_last_upstream_tx_byte_sent);
  EXPECT_FALSE(timing.has_first_upstream_rx_byte_received);
  EXPECT_FALSE(timing.has_first_upstream_rx_body_byte_received);
  EXPECT_FALSE(timing.has_last_upstream_rx_byte_received);
  EXPECT_FALSE(timing.has_first_downstream_tx_byte_sent);
  EXPECT_FALSE(timing.has_last_downstream_tx_byte_sent);
  EXPECT_FALSE(timing.has_last_downstream_ack_received);
  EXPECT_FALSE(timing.has_request_complete);
  EXPECT_FALSE(timing.has_downstream_connection_end);
}

TEST(ABIImpl, HttpCallout) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  const std::string cluster{"some_cluster"};
  uint64_t callout_id = 0;
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_http_callout(&filter, &callout_id,
                                                                   {cluster.data(), cluster.size()},
                                                                   nullptr, 0, {nullptr, 0}, 1000),
            envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders);
}

TEST(ABIImpl, Log) {
  Envoy::Logger::Registry::setLogLevel(Logger::Levels::error);
  EXPECT_FALSE(
      envoy_dynamic_module_callback_log_enabled(envoy_dynamic_module_type_log_level_Trace));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_log_enabled(envoy_dynamic_module_type_log_level_Debug));
  EXPECT_FALSE(envoy_dynamic_module_callback_log_enabled(envoy_dynamic_module_type_log_level_Info));
  EXPECT_FALSE(envoy_dynamic_module_callback_log_enabled(envoy_dynamic_module_type_log_level_Warn));
  EXPECT_TRUE(envoy_dynamic_module_callback_log_enabled(envoy_dynamic_module_type_log_level_Error));
  EXPECT_TRUE(
      envoy_dynamic_module_callback_log_enabled(envoy_dynamic_module_type_log_level_Critical));

  // Use all log levels, mostly for coverage.
  const std::string msg = "test log message";
  const std::string file = "module_source.rs";
  const envoy_dynamic_module_type_module_buffer source_file{file.data(), file.size()};
  envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level_Trace,
                                       {msg.data(), msg.size()}, source_file, 1);
  envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level_Debug,
                                       {msg.data(), msg.size()}, source_file, 2);
  envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level_Info,
                                       {msg.data(), msg.size()}, source_file, 3);
  envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level_Warn,
                                       {msg.data(), msg.size()}, source_file, 4);
  envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level_Error,
                                       {msg.data(), msg.size()}, source_file, 5);
  envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level_Critical,
                                       {msg.data(), msg.size()}, source_file, 6);
  envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level_Off,
                                       {msg.data(), msg.size()}, source_file, 7);

  // Also exercise the deprecated two-argument overload for coverage.
  envoy_dynamic_module_callback_log(envoy_dynamic_module_type_log_level_Info,
                                    {msg.data(), msg.size()});
  envoy_dynamic_module_callback_log(envoy_dynamic_module_type_log_level_Off,
                                    {msg.data(), msg.size()});
}

// Builds an ``envoy_dynamic_module_type_module_buffer`` for a string owned by the caller, the way a
// module passes strings to Envoy.
envoy_dynamic_module_type_module_buffer moduleBuffer(const std::string& str) {
  return {const_cast<char*>(str.data()), str.size()};
}

class ABIImplGenericSecretTest : public testing::Test {
protected:
  void addStaticSecret(const std::string& name, const std::string& value) {
    const std::string yaml = fmt::format(R"EOF(
name: "{}"
generic_secret:
  secret:
    inline_string: "{}"
)EOF",
                                         name, value);
    envoy::extensions::transport_sockets::tls::v3::Secret secret;
    TestUtility::loadFromYaml(yaml, secret);
    ASSERT_TRUE(context_.secret_manager_->addStaticSecret(secret).ok());
  }

  // Pushes an SDS update for the given dynamic secret, as the SDS server would.
  void pushSdsUpdate(const std::string& name, const std::string& value) {
    const std::string yaml = fmt::format(R"EOF(
name: "{}"
generic_secret:
  secret:
    inline_string: "{}"
)EOF",
                                         name, value);
    envoy::extensions::transport_sockets::tls::v3::Secret secret;
    TestUtility::loadFromYaml(yaml, secret);
    const auto decoded_resources = TestUtility::decodeResources({secret});
    EXPECT_TRUE(context_.cluster_manager_.subscription_factory_.callbacks_
                    ->onConfigUpdate(decoded_resources.refvec_, "")
                    .ok());
  }

  // Reads the secret through both the config level and the filter level callback, which must always
  // agree, and returns the value.
  std::optional<std::string> getSecret(size_t id) {
    envoy_dynamic_module_type_envoy_buffer config_result{};
    const bool config_ok = envoy_dynamic_module_callback_http_filter_config_get_generic_secret(
        filter_config_.get(), id, &config_result);
    envoy_dynamic_module_type_envoy_buffer filter_result{};
    const bool filter_ok = envoy_dynamic_module_callback_http_filter_get_generic_secret(
        filter_.get(), id, &filter_result);
    EXPECT_EQ(config_ok, filter_ok);
    if (!config_ok) {
      return std::nullopt;
    }
    EXPECT_EQ(std::string(config_result.ptr, config_result.length),
              std::string(filter_result.ptr, filter_result.length));
    return std::string(config_result.ptr, config_result.length);
  }

  void createFilterConfig(OptRef<Init::Manager> init_manager = std::nullopt) {
    filter_config_ = std::make_shared<DynamicModuleHttpFilterConfig>(
        "some_name", "some_config", DefaultMetricsNamespace, nullptr, stats_scope_, context_,
        init_manager);
    filter_ =
        std::make_unique<DynamicModuleHttpFilter>(filter_config_, stats_scope_.symbolTable(), 0);
  }

  Stats::TestUtil::TestStore stats_store_;
  Stats::TestUtil::TestScope stats_scope_{"", stats_store_};
  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  DynamicModuleHttpFilterConfigSharedPtr filter_config_;
  std::unique_ptr<DynamicModuleHttpFilter> filter_;
};

// A name with no config source resolves against the statically configured secrets.
TEST_F(ABIImplGenericSecretTest, StaticSecret) {
  addStaticSecret("static_secret", "static_value");
  createFilterConfig();

  const std::string name = "static_secret";
  const size_t id = envoy_dynamic_module_callback_http_filter_config_generic_secret_subscribe(
      filter_config_.get(), moduleBuffer(name), {nullptr, 0});
  EXPECT_EQ(id, 1); // IDs are 1-based so that 0 can signal failure.
  EXPECT_EQ(getSecret(id), "static_value");

  // A second subscription gets its own ID.
  addStaticSecret("other_secret", "other_value");
  const std::string other_name = "other_secret";
  const size_t other_id = envoy_dynamic_module_callback_http_filter_config_generic_secret_subscribe(
      filter_config_.get(), moduleBuffer(other_name), {nullptr, 0});
  EXPECT_EQ(other_id, 2);
  EXPECT_EQ(getSecret(other_id), "other_value");
  EXPECT_EQ(getSecret(id), "static_value");
}

// A config source creates an SDS subscription, and the module observes rotations through it.
TEST_F(ABIImplGenericSecretTest, DynamicSecret) {
  createFilterConfig(context_.init_manager_);

  const std::string name = "dynamic_secret";
  const std::string sds_config_source =
      R"({"api_config_source":{"api_type":"GRPC","transport_api_version":"V3",)"
      R"("grpc_services":[{"envoy_grpc":{"cluster_name":"sds_cluster"}}]}})";
  const size_t id = envoy_dynamic_module_callback_http_filter_config_generic_secret_subscribe(
      filter_config_.get(), moduleBuffer(name), moduleBuffer(sds_config_source));
  ASSERT_EQ(id, 1);

  // Nothing has been delivered yet, so the value is empty rather than unavailable.
  EXPECT_EQ(getSecret(id), "");

  pushSdsUpdate(name, "delivered_value");
  EXPECT_EQ(getSecret(id), "delivered_value");

  // A rotation is visible to the module without re-subscribing.
  pushSdsUpdate(name, "rotated_value");
  EXPECT_EQ(getSecret(id), "rotated_value");
}

TEST_F(ABIImplGenericSecretTest, SubscribeFailures) {
  addStaticSecret("static_secret", "static_value");
  createFilterConfig();

  // An empty name.
  const std::string empty_name;
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_generic_secret_subscribe(
                filter_config_.get(), moduleBuffer(empty_name), {nullptr, 0}),
            0);

  // A static secret that does not exist.
  const std::string unknown_name = "not_configured";
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_generic_secret_subscribe(
                filter_config_.get(), moduleBuffer(unknown_name), {nullptr, 0}),
            0);

  // A config source that is not valid JSON.
  const std::string name = "static_secret";
  const std::string not_json = "{not json";
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_generic_secret_subscribe(
                filter_config_.get(), moduleBuffer(name), moduleBuffer(not_json)),
            0);

  // A config source that is valid JSON but not a ConfigSource.
  const std::string wrong_message = R"({"not_a_config_source_field":true})";
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_generic_secret_subscribe(
                filter_config_.get(), moduleBuffer(name), moduleBuffer(wrong_message)),
            0);

  // A config source whose subscription cannot be created.
  const std::string bad_config_source = R"({"api_config_source":{"api_type":"GRPC"}})";
  EXPECT_CALL(context_.cluster_manager_.subscription_factory_,
              subscriptionFromConfigSource(_, _, _, _, _, _))
      .WillOnce(testing::Return(absl::InvalidArgumentError("no gRPC services configured")));
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_generic_secret_subscribe(
                filter_config_.get(), moduleBuffer(name), moduleBuffer(bad_config_source)),
            0);

  // None of the failures consumed an ID, so the next successful subscription still gets 1.
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_generic_secret_subscribe(
                filter_config_.get(), moduleBuffer(name), {nullptr, 0}),
            1);
}

// Secrets can only be subscribed to while the module's config_new hook is running.
TEST_F(ABIImplGenericSecretTest, SubscribeAfterConfigLoaded) {
  addStaticSecret("static_secret", "static_value");
  createFilterConfig();
  filter_config_->secret_subscription_frozen_.store(true, std::memory_order_release);

  const std::string name = "static_secret";
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_generic_secret_subscribe(
                filter_config_.get(), moduleBuffer(name), {nullptr, 0}),
            0);
}

TEST_F(ABIImplGenericSecretTest, ReadUnknownId) {
  addStaticSecret("static_secret", "static_value");
  createFilterConfig();

  // Nothing subscribed yet, so even the first ID is unknown.
  EXPECT_EQ(getSecret(1), std::nullopt);

  const std::string name = "static_secret";
  const size_t id = envoy_dynamic_module_callback_http_filter_config_generic_secret_subscribe(
      filter_config_.get(), moduleBuffer(name), {nullptr, 0});
  ASSERT_EQ(id, 1);
  // 0 is never a valid ID, and IDs past the end are unknown.
  EXPECT_EQ(getSecret(0), std::nullopt);
  EXPECT_EQ(getSecret(id + 1), std::nullopt);
}

TEST(ABIImpl, GetLoadShedPoint) {
  Stats::TestUtil::TestStore stats_store;
  Stats::TestUtil::TestScope stats_scope{"", stats_store};
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  testing::StrictMock<Server::MockOverloadManager> overload_manager;
  auto filter_config = std::make_shared<DynamicModuleHttpFilterConfig>(
      "some_name", "some_config", DefaultMetricsNamespace, nullptr, stats_scope, context,
      std::nullopt, overload_manager);

  testing::StrictMock<Server::MockLoadShedPoint> load_shed_point;
  EXPECT_CALL(overload_manager, getLoadShedPoint(absl::string_view("some_point")))
      .WillOnce(testing::Return(&load_shed_point));
  const std::string name = "some_point";
  EXPECT_EQ(&load_shed_point, envoy_dynamic_module_callback_http_filter_config_get_load_shed_point(
                                  filter_config.get(), {name.data(), name.size()}));
}

TEST(ABIImpl, GetLoadShedPointWithoutProvider) {
  Stats::TestUtil::TestStore stats_store;
  Stats::TestUtil::TestScope stats_scope{"", stats_store};
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto filter_config = std::make_shared<DynamicModuleHttpFilterConfig>(
      "some_name", "some_config", DefaultMetricsNamespace, nullptr, stats_scope, context);

  const std::string name = "some_point";
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_http_filter_config_get_load_shed_point(
                         filter_config.get(), {name.data(), name.size()}));
}

TEST(ABIImpl, Stats) {
  Stats::TestUtil::TestStore stats_store;
  Stats::TestUtil::TestScope stats_scope{"", stats_store};
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto filter_config = std::make_shared<DynamicModuleHttpFilterConfig>(
      "some_name", "some_config", DefaultMetricsNamespace, nullptr, stats_scope, context);
  DynamicModuleHttpFilter filter{filter_config, stats_scope.symbolTable(), 0};

  const std::string counter_vec_name{"some_counter_vec"};
  const std::string counter_vec_label_name{"some_label"};
  std::vector<envoy_dynamic_module_type_module_buffer> counter_vec_labels = {
      {const_cast<char*>(counter_vec_label_name.data()), counter_vec_label_name.size()},
  };
  size_t counter_vec_id;
  auto result = envoy_dynamic_module_callback_http_filter_config_define_counter(
      filter_config.get(), {counter_vec_name.data(), counter_vec_name.size()},
      counter_vec_labels.data(), counter_vec_labels.size(), &counter_vec_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);

  const std::string counter_vec_label_value{"some_value"};
  std::vector<envoy_dynamic_module_type_module_buffer> counter_vec_labels_values = {
      {const_cast<char*>(counter_vec_label_value.data()), counter_vec_label_value.size()},
  };
  result = envoy_dynamic_module_callback_http_filter_increment_counter(
      &filter, counter_vec_id, counter_vec_labels_values.data(), counter_vec_labels_values.size(),
      10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  Stats::CounterOptConstRef counter_vec = stats_store.findCounterByString(
      "dynamicmodulescustom.some_counter_vec.some_label.some_value");
  EXPECT_TRUE(counter_vec.has_value());
  EXPECT_EQ(counter_vec->value(), 10);
  result = envoy_dynamic_module_callback_http_filter_increment_counter(
      &filter, counter_vec_id, counter_vec_labels_values.data(), counter_vec_labels_values.size(),
      10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(counter_vec->value(), 20);
  result = envoy_dynamic_module_callback_http_filter_increment_counter(
      &filter, counter_vec_id, counter_vec_labels_values.data(), counter_vec_labels_values.size(),
      42);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(counter_vec->value(), 62);

  const std::string counter_no_labels_name{"some_counter_no_labels"};
  size_t counter_no_labels_id;
  result = envoy_dynamic_module_callback_http_filter_config_define_counter(
      filter_config.get(), {counter_no_labels_name.data(), counter_no_labels_name.size()}, nullptr,
      0, &counter_no_labels_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  Stats::CounterOptConstRef counter_no_labels =
      stats_store.findCounterByString("dynamicmodulescustom.some_counter_no_labels");
  EXPECT_TRUE(counter_no_labels.has_value());
  EXPECT_EQ(counter_no_labels->value(), 0);
  result = envoy_dynamic_module_callback_http_filter_increment_counter(
      &filter, counter_no_labels_id, nullptr, 0, 15);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(counter_no_labels->value(), 15);
  result = envoy_dynamic_module_callback_http_filter_increment_counter(
      &filter, counter_no_labels_id, nullptr, 0, 25);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(counter_no_labels->value(), 40);

  const std::string gauge_vec_name{"some_gauge_vec"};
  const std::string gauge_vec_label_name{"some_label"};
  std::vector<envoy_dynamic_module_type_module_buffer> gauge_vec_labels = {
      {const_cast<char*>(gauge_vec_label_name.data()), gauge_vec_label_name.size()},
  };
  size_t gauge_vec_id;
  result = envoy_dynamic_module_callback_http_filter_config_define_gauge(
      filter_config.get(), {gauge_vec_name.data(), gauge_vec_name.size()}, gauge_vec_labels.data(),
      gauge_vec_labels.size(), &gauge_vec_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);

  const std::string gauge_vec_label_value{"some_value"};
  std::vector<envoy_dynamic_module_type_module_buffer> gauge_vec_labels_values = {
      {const_cast<char*>(gauge_vec_label_value.data()), gauge_vec_label_value.size()},
  };
  result = envoy_dynamic_module_callback_http_filter_increment_gauge(
      &filter, gauge_vec_id, gauge_vec_labels_values.data(), gauge_vec_labels_values.size(), 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  Stats::GaugeOptConstRef gauge_vec =
      stats_store.findGaugeByString("dynamicmodulescustom.some_gauge_vec.some_label.some_value");
  EXPECT_TRUE(gauge_vec.has_value());
  EXPECT_EQ(gauge_vec->value(), 10);
  result = envoy_dynamic_module_callback_http_filter_increment_gauge(
      &filter, gauge_vec_id, gauge_vec_labels_values.data(), gauge_vec_labels_values.size(), 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(gauge_vec->value(), 20);
  result = envoy_dynamic_module_callback_http_filter_decrement_gauge(
      &filter, gauge_vec_id, gauge_vec_labels_values.data(), gauge_vec_labels_values.size(), 12);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(gauge_vec->value(), 8);
  result = envoy_dynamic_module_callback_http_filter_set_gauge(
      &filter, gauge_vec_id, gauge_vec_labels_values.data(), gauge_vec_labels_values.size(), 9001);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(gauge_vec->value(), 9001);

  const std::string gauge_no_labels_name{"some_gauge_no_labels"};
  size_t gauge_no_labels_id;
  result = envoy_dynamic_module_callback_http_filter_config_define_gauge(
      filter_config.get(), {gauge_no_labels_name.data(), gauge_no_labels_name.size()}, nullptr, 0,
      &gauge_no_labels_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  Stats::GaugeOptConstRef gauge_no_labels =
      stats_store.findGaugeByString("dynamicmodulescustom.some_gauge_no_labels");
  EXPECT_TRUE(gauge_no_labels.has_value());
  EXPECT_EQ(gauge_no_labels->value(), 0);
  result = envoy_dynamic_module_callback_http_filter_increment_gauge(&filter, gauge_no_labels_id,
                                                                     nullptr, 0, 15);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(gauge_no_labels->value(), 15);
  result = envoy_dynamic_module_callback_http_filter_decrement_gauge(&filter, gauge_no_labels_id,
                                                                     nullptr, 0, 5);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(gauge_no_labels->value(), 10);
  result = envoy_dynamic_module_callback_http_filter_set_gauge(&filter, gauge_no_labels_id, nullptr,
                                                               0, 42);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(gauge_no_labels->value(), 42);

  const std::string histogram_vec_name{"some_histogram_vec"};
  const std::string histogram_vec_label_name{"some_label"};
  std::vector<envoy_dynamic_module_type_module_buffer> histogram_vec_labels = {
      {const_cast<char*>(histogram_vec_label_name.data()), histogram_vec_label_name.size()},
  };
  size_t histogram_vec_id;
  result = envoy_dynamic_module_callback_http_filter_config_define_histogram(
      filter_config.get(), {histogram_vec_name.data(), histogram_vec_name.size()},
      histogram_vec_labels.data(), histogram_vec_labels.size(), &histogram_vec_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);

  const std::string histogram_vec_label_value{"some_value"};
  std::vector<envoy_dynamic_module_type_module_buffer> histogram_vec_labels_values = {
      {const_cast<char*>(histogram_vec_label_value.data()), histogram_vec_label_value.size()},
  };
  result = envoy_dynamic_module_callback_http_filter_record_histogram_value(
      &filter, histogram_vec_id, histogram_vec_labels_values.data(),
      histogram_vec_labels_values.size(), 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  Stats::HistogramOptConstRef histogram_vec = stats_store.findHistogramByString(
      "dynamicmodulescustom.some_histogram_vec.some_label.some_value");
  EXPECT_TRUE(histogram_vec.has_value());
  EXPECT_EQ(stats_store.histogramValues(
                "dynamicmodulescustom.some_histogram_vec.some_label.some_value", false),
            (std::vector<uint64_t>{10}));
  result = envoy_dynamic_module_callback_http_filter_record_histogram_value(
      &filter, histogram_vec_id, histogram_vec_labels_values.data(),
      histogram_vec_labels_values.size(), 42);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(stats_store.histogramValues(
                "dynamicmodulescustom.some_histogram_vec.some_label.some_value", false),
            (std::vector<uint64_t>{10, 42}));

  const std::string histogram_no_labels_name{"some_histogram_no_labels"};
  size_t histogram_no_labels_id;
  result = envoy_dynamic_module_callback_http_filter_config_define_histogram(
      filter_config.get(), {histogram_no_labels_name.data(), histogram_no_labels_name.size()},
      nullptr, 0, &histogram_no_labels_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  Stats::HistogramOptConstRef histogram_no_labels =
      stats_store.findHistogramByString("dynamicmodulescustom.some_histogram_no_labels");
  EXPECT_TRUE(histogram_no_labels.has_value());
  EXPECT_FALSE(
      stats_store.histogramRecordedValues("dynamicmodulescustom.some_histogram_no_labels"));
  result = envoy_dynamic_module_callback_http_filter_record_histogram_value(
      &filter, histogram_no_labels_id, nullptr, 0, 15);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(stats_store.histogramValues("dynamicmodulescustom.some_histogram_no_labels", false),
            (std::vector<uint64_t>{15}));
  result = envoy_dynamic_module_callback_http_filter_record_histogram_value(
      &filter, histogram_no_labels_id, nullptr, 0, 25);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(stats_store.histogramValues("dynamicmodulescustom.some_histogram_no_labels", false),
            (std::vector<uint64_t>{15, 25}));

  // test using invalid stat id
  size_t invalid_stat_id = 9999;
  result = envoy_dynamic_module_callback_http_filter_increment_counter(
      &filter, invalid_stat_id, counter_vec_labels_values.data(), counter_vec_labels_values.size(),
      10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_MetricNotFound);
  result = envoy_dynamic_module_callback_http_filter_increment_counter(&filter, invalid_stat_id,
                                                                       nullptr, 0, 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_MetricNotFound);
  result = envoy_dynamic_module_callback_http_filter_increment_gauge(
      &filter, invalid_stat_id, gauge_vec_labels_values.data(), gauge_vec_labels_values.size(), 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_MetricNotFound);
  result = envoy_dynamic_module_callback_http_filter_increment_gauge(&filter, invalid_stat_id,
                                                                     nullptr, 0, 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_MetricNotFound);
  result = envoy_dynamic_module_callback_http_filter_decrement_gauge(
      &filter, invalid_stat_id, gauge_vec_labels_values.data(), gauge_vec_labels_values.size(), 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_MetricNotFound);
  result = envoy_dynamic_module_callback_http_filter_decrement_gauge(&filter, invalid_stat_id,
                                                                     nullptr, 0, 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_MetricNotFound);
  result = envoy_dynamic_module_callback_http_filter_set_gauge(
      &filter, invalid_stat_id, gauge_vec_labels_values.data(), gauge_vec_labels_values.size(), 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_MetricNotFound);
  result =
      envoy_dynamic_module_callback_http_filter_set_gauge(&filter, invalid_stat_id, nullptr, 0, 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_MetricNotFound);
  result = envoy_dynamic_module_callback_http_filter_record_histogram_value(
      &filter, invalid_stat_id, histogram_vec_labels_values.data(),
      histogram_vec_labels_values.size(), 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_MetricNotFound);
  result = envoy_dynamic_module_callback_http_filter_record_histogram_value(
      &filter, invalid_stat_id, nullptr, 0, 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_MetricNotFound);

  // test using invalid labels
  const std::string lable_value = "invalid_value";
  std::vector<envoy_dynamic_module_type_module_buffer> invalid_labels = {
      {const_cast<char*>(lable_value.data()), lable_value.size()},
      {const_cast<char*>(lable_value.data()), lable_value.size()},
  };
  result = envoy_dynamic_module_callback_http_filter_increment_counter(
      &filter, counter_vec_id, invalid_labels.data(), invalid_labels.size(), 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_InvalidLabels);
  result = envoy_dynamic_module_callback_http_filter_increment_gauge(
      &filter, gauge_vec_id, invalid_labels.data(), invalid_labels.size(), 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_InvalidLabels);
  result = envoy_dynamic_module_callback_http_filter_record_histogram_value(
      &filter, histogram_vec_id, invalid_labels.data(), invalid_labels.size(), 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_InvalidLabels);

  // test stat creation after freezing
  filter_config->stat_creation_frozen_.store(true, std::memory_order_release);
  result = envoy_dynamic_module_callback_http_filter_config_define_counter(
      filter_config.get(), {counter_vec_name.data(), counter_vec_name.size()},
      counter_vec_labels.data(), counter_vec_labels.size(), &counter_vec_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Frozen);
  result = envoy_dynamic_module_callback_http_filter_config_define_counter(
      filter_config.get(), {counter_no_labels_name.data(), counter_no_labels_name.size()}, nullptr,
      0, &counter_no_labels_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Frozen);
  result = envoy_dynamic_module_callback_http_filter_config_define_gauge(
      filter_config.get(), {gauge_vec_name.data(), gauge_vec_name.size()}, gauge_vec_labels.data(),
      gauge_vec_labels.size(), &gauge_vec_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Frozen);
  result = envoy_dynamic_module_callback_http_filter_config_define_gauge(
      filter_config.get(), {gauge_no_labels_name.data(), gauge_no_labels_name.size()}, nullptr, 0,
      &gauge_no_labels_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Frozen);
  result = envoy_dynamic_module_callback_http_filter_config_define_histogram(
      filter_config.get(), {histogram_vec_name.data(), histogram_vec_name.size()},
      histogram_vec_labels.data(), histogram_vec_labels.size(), &histogram_vec_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Frozen);
  result = envoy_dynamic_module_callback_http_filter_config_define_histogram(
      filter_config.get(), {histogram_no_labels_name.data(), histogram_no_labels_name.size()},
      nullptr, 0, &histogram_no_labels_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Frozen);
}

// A labeled record encodes its label values for that call alone, so recording the same labels many
// times on one filter does not grow the heap once the metrics exist. The second label value is too
// long for the per thread child cache, so every record resolves its child through the stats store.
TEST(ABIImpl, LabeledStatsDoNotGrowWithRecords) {
  Stats::IsolatedStoreImpl stats_store;
  Stats::Scope& stats_scope = *stats_store.rootScope();
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto filter_config = std::make_shared<DynamicModuleHttpFilterConfig>(
      "some_name", "some_config", DefaultMetricsNamespace, nullptr, stats_scope, context);
  DynamicModuleHttpFilter filter{filter_config, stats_scope.symbolTable(), 0};

  const std::string first_label{"first_label"};
  const std::string second_label{"second_label"};
  std::vector<envoy_dynamic_module_type_module_buffer> label_names = {
      {const_cast<char*>(first_label.data()), first_label.size()},
      {const_cast<char*>(second_label.data()), second_label.size()},
  };
  const std::string counter_name{"labeled_counter"};
  const std::string gauge_name{"labeled_gauge"};
  const std::string histogram_name{"labeled_histogram"};
  size_t counter_id;
  size_t gauge_id;
  size_t histogram_id;
  ASSERT_EQ(envoy_dynamic_module_callback_http_filter_config_define_counter(
                filter_config.get(), {counter_name.data(), counter_name.size()}, label_names.data(),
                label_names.size(), &counter_id),
            envoy_dynamic_module_type_metrics_result_Success);
  ASSERT_EQ(envoy_dynamic_module_callback_http_filter_config_define_gauge(
                filter_config.get(), {gauge_name.data(), gauge_name.size()}, label_names.data(),
                label_names.size(), &gauge_id),
            envoy_dynamic_module_type_metrics_result_Success);
  ASSERT_EQ(envoy_dynamic_module_callback_http_filter_config_define_histogram(
                filter_config.get(), {histogram_name.data(), histogram_name.size()},
                label_names.data(), label_names.size(), &histogram_id),
            envoy_dynamic_module_type_metrics_result_Success);

  const std::string first_value{"first_value"};
  const std::string second_value(ThreadLocalMetricVecCache::MaxKeyLength, 'v');
  std::vector<envoy_dynamic_module_type_module_buffer> label_values = {
      {const_cast<char*>(first_value.data()), first_value.size()},
      {const_cast<char*>(second_value.data()), second_value.size()},
  };
  ASSERT_NE(filter_config->metricVecCache(), nullptr);
  char key_buffer[ThreadLocalMetricVecCache::MaxKeyLength];
  ASSERT_TRUE(ThreadLocalMetricVecCache::makeKey(counter_id, label_values.data(),
                                                 label_values.size(), key_buffer)
                  .empty());
  const auto record = [&]() {
    EXPECT_EQ(envoy_dynamic_module_callback_http_filter_increment_counter(
                  &filter, counter_id, label_values.data(), label_values.size(), 1),
              envoy_dynamic_module_type_metrics_result_Success);
    EXPECT_EQ(envoy_dynamic_module_callback_http_filter_increment_gauge(
                  &filter, gauge_id, label_values.data(), label_values.size(), 2),
              envoy_dynamic_module_type_metrics_result_Success);
    EXPECT_EQ(envoy_dynamic_module_callback_http_filter_decrement_gauge(
                  &filter, gauge_id, label_values.data(), label_values.size(), 1),
              envoy_dynamic_module_type_metrics_result_Success);
    EXPECT_EQ(envoy_dynamic_module_callback_http_filter_set_gauge(
                  &filter, gauge_id, label_values.data(), label_values.size(), 1),
              envoy_dynamic_module_type_metrics_result_Success);
    EXPECT_EQ(envoy_dynamic_module_callback_http_filter_record_histogram_value(
                  &filter, histogram_id, label_values.data(), label_values.size(), 1),
              envoy_dynamic_module_type_metrics_result_Success);
  };

  // The first records create the metrics, which the scope keeps.
  for (int i = 0; i < 100; ++i) {
    record();
  }
  const size_t before = Memory::Stats::totalCurrentlyAllocated();
  for (int i = 0; i < 10000; ++i) {
    record();
  }
  const size_t after = Memory::Stats::totalCurrentlyAllocated();
  // A filter that kept each record's encoded label values would hold about 100000 of them here. The
  // bound is checked only where the heap can be measured, as for MemoryTest.
  const size_t growth = after > before ? after - before : 0;
  ENVOY_LOG_MISC(info, "heap growth over the measured records: {} bytes", growth);
  if (Memory::TestUtil::MemoryTest::mode() != Memory::TestUtil::MemoryTest::Mode::Disabled) {
    EXPECT_LT(growth, 64 * 1024);
  }

  // Every record reached the one labeled counter.
  size_t labeled_counters = 0;
  for (const Stats::CounterSharedPtr& counter : stats_store.counters()) {
    if (counter->name().find(counter_name) != std::string::npos) {
      ++labeled_counters;
      EXPECT_EQ(10100, counter->value());
      EXPECT_EQ(2, counter->tags().size());
    }
  }
  EXPECT_EQ(1, labeled_counters);
}

// Metrics can also be emitted directly from the filter config context (e.g. from a scheduled
// background task), without a per-stream filter. This mirrors the per-stream Stats test above but
// uses the envoy_dynamic_module_callback_http_filter_config_* emission callbacks.
TEST(ABIImpl, ConfigStats) {
  Stats::TestUtil::TestStore stats_store;
  Stats::TestUtil::TestScope stats_scope{"", stats_store};
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto filter_config = std::make_shared<DynamicModuleHttpFilterConfig>(
      "some_name", "some_config", DefaultMetricsNamespace, nullptr, stats_scope, context);

  // counter with labels
  const std::string counter_vec_name{"some_counter_vec"};
  const std::string counter_vec_label_name{"some_label"};
  std::vector<envoy_dynamic_module_type_module_buffer> counter_vec_labels = {
      {const_cast<char*>(counter_vec_label_name.data()), counter_vec_label_name.size()},
  };
  size_t counter_vec_id;
  auto result = envoy_dynamic_module_callback_http_filter_config_define_counter(
      filter_config.get(), {counter_vec_name.data(), counter_vec_name.size()},
      counter_vec_labels.data(), counter_vec_labels.size(), &counter_vec_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);

  const std::string counter_vec_label_value{"some_value"};
  std::vector<envoy_dynamic_module_type_module_buffer> counter_vec_labels_values = {
      {const_cast<char*>(counter_vec_label_value.data()), counter_vec_label_value.size()},
  };
  result = envoy_dynamic_module_callback_http_filter_config_increment_counter(
      filter_config.get(), counter_vec_id, counter_vec_labels_values.data(),
      counter_vec_labels_values.size(), 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  Stats::CounterOptConstRef counter_vec = stats_store.findCounterByString(
      "dynamicmodulescustom.some_counter_vec.some_label.some_value");
  EXPECT_TRUE(counter_vec.has_value());
  EXPECT_EQ(counter_vec->value(), 10);
  result = envoy_dynamic_module_callback_http_filter_config_increment_counter(
      filter_config.get(), counter_vec_id, counter_vec_labels_values.data(),
      counter_vec_labels_values.size(), 42);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(counter_vec->value(), 52);

  // counter without labels
  const std::string counter_no_labels_name{"some_counter_no_labels"};
  size_t counter_no_labels_id;
  result = envoy_dynamic_module_callback_http_filter_config_define_counter(
      filter_config.get(), {counter_no_labels_name.data(), counter_no_labels_name.size()}, nullptr,
      0, &counter_no_labels_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  result = envoy_dynamic_module_callback_http_filter_config_increment_counter(
      filter_config.get(), counter_no_labels_id, nullptr, 0, 15);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  Stats::CounterOptConstRef counter_no_labels =
      stats_store.findCounterByString("dynamicmodulescustom.some_counter_no_labels");
  EXPECT_TRUE(counter_no_labels.has_value());
  EXPECT_EQ(counter_no_labels->value(), 15);

  // gauge with labels
  const std::string gauge_vec_name{"some_gauge_vec"};
  const std::string gauge_vec_label_name{"some_label"};
  std::vector<envoy_dynamic_module_type_module_buffer> gauge_vec_labels = {
      {const_cast<char*>(gauge_vec_label_name.data()), gauge_vec_label_name.size()},
  };
  size_t gauge_vec_id;
  result = envoy_dynamic_module_callback_http_filter_config_define_gauge(
      filter_config.get(), {gauge_vec_name.data(), gauge_vec_name.size()}, gauge_vec_labels.data(),
      gauge_vec_labels.size(), &gauge_vec_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);

  const std::string gauge_vec_label_value{"some_value"};
  std::vector<envoy_dynamic_module_type_module_buffer> gauge_vec_labels_values = {
      {const_cast<char*>(gauge_vec_label_value.data()), gauge_vec_label_value.size()},
  };
  result = envoy_dynamic_module_callback_http_filter_config_increment_gauge(
      filter_config.get(), gauge_vec_id, gauge_vec_labels_values.data(),
      gauge_vec_labels_values.size(), 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  Stats::GaugeOptConstRef gauge_vec =
      stats_store.findGaugeByString("dynamicmodulescustom.some_gauge_vec.some_label.some_value");
  EXPECT_TRUE(gauge_vec.has_value());
  EXPECT_EQ(gauge_vec->value(), 10);
  result = envoy_dynamic_module_callback_http_filter_config_decrement_gauge(
      filter_config.get(), gauge_vec_id, gauge_vec_labels_values.data(),
      gauge_vec_labels_values.size(), 2);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(gauge_vec->value(), 8);
  result = envoy_dynamic_module_callback_http_filter_config_set_gauge(
      filter_config.get(), gauge_vec_id, gauge_vec_labels_values.data(),
      gauge_vec_labels_values.size(), 9001);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(gauge_vec->value(), 9001);

  // gauge without labels
  const std::string gauge_no_labels_name{"some_gauge_no_labels"};
  size_t gauge_no_labels_id;
  result = envoy_dynamic_module_callback_http_filter_config_define_gauge(
      filter_config.get(), {gauge_no_labels_name.data(), gauge_no_labels_name.size()}, nullptr, 0,
      &gauge_no_labels_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  result = envoy_dynamic_module_callback_http_filter_config_increment_gauge(
      filter_config.get(), gauge_no_labels_id, nullptr, 0, 15);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  result = envoy_dynamic_module_callback_http_filter_config_decrement_gauge(
      filter_config.get(), gauge_no_labels_id, nullptr, 0, 5);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  result = envoy_dynamic_module_callback_http_filter_config_set_gauge(
      filter_config.get(), gauge_no_labels_id, nullptr, 0, 42);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  Stats::GaugeOptConstRef gauge_no_labels =
      stats_store.findGaugeByString("dynamicmodulescustom.some_gauge_no_labels");
  EXPECT_TRUE(gauge_no_labels.has_value());
  EXPECT_EQ(gauge_no_labels->value(), 42);

  // histogram with labels
  const std::string histogram_vec_name{"some_histogram_vec"};
  const std::string histogram_vec_label_name{"some_label"};
  std::vector<envoy_dynamic_module_type_module_buffer> histogram_vec_labels = {
      {const_cast<char*>(histogram_vec_label_name.data()), histogram_vec_label_name.size()},
  };
  size_t histogram_vec_id;
  result = envoy_dynamic_module_callback_http_filter_config_define_histogram(
      filter_config.get(), {histogram_vec_name.data(), histogram_vec_name.size()},
      histogram_vec_labels.data(), histogram_vec_labels.size(), &histogram_vec_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);

  const std::string histogram_vec_label_value{"some_value"};
  std::vector<envoy_dynamic_module_type_module_buffer> histogram_vec_labels_values = {
      {const_cast<char*>(histogram_vec_label_value.data()), histogram_vec_label_value.size()},
  };
  result = envoy_dynamic_module_callback_http_filter_config_record_histogram_value(
      filter_config.get(), histogram_vec_id, histogram_vec_labels_values.data(),
      histogram_vec_labels_values.size(), 10);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  Stats::HistogramOptConstRef histogram_vec = stats_store.findHistogramByString(
      "dynamicmodulescustom.some_histogram_vec.some_label.some_value");
  EXPECT_TRUE(histogram_vec.has_value());
  EXPECT_EQ(stats_store.histogramValues(
                "dynamicmodulescustom.some_histogram_vec.some_label.some_value", false),
            (std::vector<uint64_t>{10}));

  // histogram without labels
  const std::string histogram_no_labels_name{"some_histogram_no_labels"};
  size_t histogram_no_labels_id;
  result = envoy_dynamic_module_callback_http_filter_config_define_histogram(
      filter_config.get(), {histogram_no_labels_name.data(), histogram_no_labels_name.size()},
      nullptr, 0, &histogram_no_labels_id);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  result = envoy_dynamic_module_callback_http_filter_config_record_histogram_value(
      filter_config.get(), histogram_no_labels_id, nullptr, 0, 15);
  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(stats_store.histogramValues("dynamicmodulescustom.some_histogram_no_labels", false),
            (std::vector<uint64_t>{15}));

  // test using invalid stat id
  size_t invalid_stat_id = 9999;
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_increment_counter(
                filter_config.get(), invalid_stat_id, nullptr, 0, 10),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_increment_gauge(
                filter_config.get(), invalid_stat_id, nullptr, 0, 10),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_decrement_gauge(
                filter_config.get(), invalid_stat_id, nullptr, 0, 10),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_set_gauge(
                filter_config.get(), invalid_stat_id, nullptr, 0, 10),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_record_histogram_value(
                filter_config.get(), invalid_stat_id, nullptr, 0, 10),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);

  // test using invalid stat id with labels present, which resolves against the *Vec lookups
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_increment_counter(
                filter_config.get(), invalid_stat_id, counter_vec_labels_values.data(),
                counter_vec_labels_values.size(), 10),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_increment_gauge(
                filter_config.get(), invalid_stat_id, gauge_vec_labels_values.data(),
                gauge_vec_labels_values.size(), 10),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_decrement_gauge(
                filter_config.get(), invalid_stat_id, gauge_vec_labels_values.data(),
                gauge_vec_labels_values.size(), 10),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_set_gauge(
                filter_config.get(), invalid_stat_id, gauge_vec_labels_values.data(),
                gauge_vec_labels_values.size(), 10),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_record_histogram_value(
                filter_config.get(), invalid_stat_id, histogram_vec_labels_values.data(),
                histogram_vec_labels_values.size(), 10),
            envoy_dynamic_module_type_metrics_result_MetricNotFound);

  // test using invalid labels
  const std::string label_value = "invalid_value";
  std::vector<envoy_dynamic_module_type_module_buffer> invalid_labels = {
      {const_cast<char*>(label_value.data()), label_value.size()},
      {const_cast<char*>(label_value.data()), label_value.size()},
  };
  EXPECT_EQ(
      envoy_dynamic_module_callback_http_filter_config_increment_counter(
          filter_config.get(), counter_vec_id, invalid_labels.data(), invalid_labels.size(), 10),
      envoy_dynamic_module_type_metrics_result_InvalidLabels);
  EXPECT_EQ(
      envoy_dynamic_module_callback_http_filter_config_increment_gauge(
          filter_config.get(), gauge_vec_id, invalid_labels.data(), invalid_labels.size(), 10),
      envoy_dynamic_module_type_metrics_result_InvalidLabels);
  EXPECT_EQ(
      envoy_dynamic_module_callback_http_filter_config_decrement_gauge(
          filter_config.get(), gauge_vec_id, invalid_labels.data(), invalid_labels.size(), 10),
      envoy_dynamic_module_type_metrics_result_InvalidLabels);
  EXPECT_EQ(
      envoy_dynamic_module_callback_http_filter_config_set_gauge(
          filter_config.get(), gauge_vec_id, invalid_labels.data(), invalid_labels.size(), 10),
      envoy_dynamic_module_type_metrics_result_InvalidLabels);
  EXPECT_EQ(
      envoy_dynamic_module_callback_http_filter_config_record_histogram_value(
          filter_config.get(), histogram_vec_id, invalid_labels.data(), invalid_labels.size(), 10),
      envoy_dynamic_module_type_metrics_result_InvalidLabels);
}

namespace {

using DefineMetricFn = decltype(&envoy_dynamic_module_callback_http_filter_config_define_counter);
using RecordFilterMetricFn = decltype(&envoy_dynamic_module_callback_http_filter_increment_counter);
using RecordConfigMetricFn =
    decltype(&envoy_dynamic_module_callback_http_filter_config_increment_counter);

// Builds module buffers that point into `values`, which must outlive them.
std::vector<envoy_dynamic_module_type_module_buffer>
moduleBuffers(const std::vector<std::string>& values) {
  std::vector<envoy_dynamic_module_type_module_buffer> buffers;
  buffers.reserve(values.size());
  for (const std::string& value : values) {
    buffers.push_back(moduleBuffer(value));
  }
  return buffers;
}

size_t defineMetric(DefineMetricFn define, DynamicModuleHttpFilterConfig& config,
                    const std::string& name, const std::vector<std::string>& label_names) {
  auto names = moduleBuffers(label_names);
  size_t id = 0;
  EXPECT_EQ(define(&config, {name.data(), name.size()}, names.data(), names.size(), &id),
            envoy_dynamic_module_type_metrics_result_Success);
  return id;
}

envoy_dynamic_module_type_metrics_result
recordOnFilter(RecordFilterMetricFn record, DynamicModuleHttpFilter& filter, size_t id,
               const std::vector<std::string>& label_values, uint64_t value) {
  auto values = moduleBuffers(label_values);
  return record(&filter, id, values.data(), values.size(), value);
}

envoy_dynamic_module_type_metrics_result
recordOnConfig(RecordConfigMetricFn record, DynamicModuleHttpFilterConfig& config, size_t id,
               const std::vector<std::string>& label_values, uint64_t value) {
  auto values = moduleBuffers(label_values);
  return record(&config, id, values.data(), values.size(), value);
}

uint64_t counterValue(const Stats::TestUtil::TestStore& store, const std::string& name) {
  Stats::CounterOptConstRef counter = store.findCounterByString(name);
  EXPECT_TRUE(counter.has_value()) << name;
  return counter.has_value() ? counter->value() : 0;
}

// The key the cache stores for metric `id` and `label_values`.
std::string cacheKey(size_t id, const std::vector<std::string>& label_values) {
  auto values = moduleBuffers(label_values);
  char buffer[ThreadLocalMetricVecCache::MaxKeyLength];
  return std::string(ThreadLocalMetricVecCache::makeKey(id, values.data(), values.size(), buffer));
}

// Reads a histogram's recorded values, and fails the test rather than the binary when there are
// none.
std::vector<uint64_t> histogramValuesIfRecorded(Stats::TestUtil::TestStore& store,
                                                const std::string& name) {
  const bool recorded = store.histogramRecordedValues(name);
  EXPECT_TRUE(recorded) << name;
  return recorded ? store.histogramValues(name, false) : std::vector<uint64_t>{};
}

uint64_t gaugeValue(const Stats::TestUtil::TestStore& store, const std::string& name) {
  Stats::GaugeOptConstRef gauge = store.findGaugeByString(name);
  EXPECT_TRUE(gauge.has_value()) << name;
  return gauge.has_value() ? gauge->value() : 0;
}

// A thread local instance that registers the test thread as the main thread, as a server does.
class TestThreadLocal {
public:
  TestThreadLocal()
      : api_(Api::createApiForTest()), dispatcher_(api_->allocateDispatcher("test_thread")) {
    tls_.registerThread(*dispatcher_, true);
  }
  ~TestThreadLocal() {
    tls_.shutdownGlobalThreading();
    tls_.shutdownThread();
  }
  ThreadLocal::InstanceImpl& tls() { return tls_; }

private:
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  ThreadLocal::InstanceImpl tls_;
};

} // namespace

// The filter path, which caches each child per thread, records the same values as the config
// path, which resolves every child through the stats store, for every metric type with and without
// labels. The tuples include two that a key without length prefixes would confuse, two with an
// empty value, one given once as an empty string and once as a null buffer, and one tuple recorded
// on two metrics with the same label names.
TEST(ABIImpl, CachedLabeledMetricsMatchStoreResolvedMetrics) {
  Stats::TestUtil::TestStore stats_store;
  Stats::TestUtil::TestScope stats_scope{"", stats_store};
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto cached = std::make_shared<DynamicModuleHttpFilterConfig>(
      "some_name", "some_config", "cached", nullptr, stats_scope, context);
  auto reference = std::make_shared<DynamicModuleHttpFilterConfig>(
      "some_name", "some_config", "reference", nullptr, stats_scope, context);

  const DefineMetricFn counter = envoy_dynamic_module_callback_http_filter_config_define_counter;
  const DefineMetricFn gauge = envoy_dynamic_module_callback_http_filter_config_define_gauge;
  const DefineMetricFn histogram =
      envoy_dynamic_module_callback_http_filter_config_define_histogram;
  struct Metric {
    DefineMetricFn define;
    std::string name;
    std::vector<std::string> label_names;
  };
  const std::vector<Metric> metrics = {
      {counter, "c0", {}},
      {counter, "c1", {"k1"}},
      {counter, "c1b", {"k1"}},
      {counter, "c2", {"k1", "k2"}},
      {counter, "c3", {"k1", "k2", "k3"}},
      {gauge, "g0", {}},
      {gauge, "g2", {"k1", "k2"}},
      {histogram, "h0", {}},
      {histogram, "h2", {"k1", "k2"}},
  };
  std::vector<size_t> ids;
  for (const Metric& metric : metrics) {
    ids.push_back(defineMetric(metric.define, *cached, metric.name, metric.label_names));
    EXPECT_EQ(defineMetric(metric.define, *reference, metric.name, metric.label_names), ids.back());
  }

  const RecordFilterMetricFn add = envoy_dynamic_module_callback_http_filter_increment_counter;
  const RecordConfigMetricFn config_add =
      envoy_dynamic_module_callback_http_filter_config_increment_counter;
  const RecordFilterMetricFn inc = envoy_dynamic_module_callback_http_filter_increment_gauge;
  const RecordConfigMetricFn config_inc =
      envoy_dynamic_module_callback_http_filter_config_increment_gauge;
  const RecordFilterMetricFn dec = envoy_dynamic_module_callback_http_filter_decrement_gauge;
  const RecordConfigMetricFn config_dec =
      envoy_dynamic_module_callback_http_filter_config_decrement_gauge;
  const RecordFilterMetricFn set = envoy_dynamic_module_callback_http_filter_set_gauge;
  const RecordConfigMetricFn config_set =
      envoy_dynamic_module_callback_http_filter_config_set_gauge;
  const RecordFilterMetricFn record =
      envoy_dynamic_module_callback_http_filter_record_histogram_value;
  const RecordConfigMetricFn config_record =
      envoy_dynamic_module_callback_http_filter_config_record_histogram_value;
  struct Record {
    RecordFilterMetricFn on_filter;
    RecordConfigMetricFn on_config;
    size_t metric;
    std::vector<std::string> label_values;
    uint64_t value;
  };
  const std::vector<Record> records = {
      {add, config_add, 0, {}, 3},
      {add, config_add, 1, {"x"}, 1},
      {add, config_add, 2, {"x"}, 5},
      {add, config_add, 1, {"x"}, 2},
      {add, config_add, 3, {"a", "bc"}, 1},
      {add, config_add, 3, {"ab", "c"}, 10},
      {add, config_add, 3, {"a", "bc"}, 100},
      {add, config_add, 3, {"x", ""}, 4},
      {add, config_add, 4, {"p", "q", "r"}, 7},
      {add, config_add, 4, {"p", "q", "s"}, 8},
      {add, config_add, 4, {"p", "q", "r"}, 9},
      {inc, config_inc, 5, {}, 4},
      {inc, config_inc, 6, {"a", "bc"}, 10},
      {dec, config_dec, 6, {"a", "bc"}, 3},
      {inc, config_inc, 6, {"ab", "c"}, 5},
      {set, config_set, 6, {"ab", "c"}, 42},
      {dec, config_dec, 6, {"ab", "c"}, 2},
      {inc, config_inc, 6, {"a", "bc"}, 1},
      {record, config_record, 7, {}, 11},
      {record, config_record, 8, {"a", "bc"}, 10},
      {record, config_record, 8, {"ab", "c"}, 20},
      {record, config_record, 8, {"a", "bc"}, 30},
  };
  // Two streams take turns, so a child that one stream cached serves the other.
  DynamicModuleHttpFilter first{cached, stats_scope.symbolTable(), 0};
  DynamicModuleHttpFilter second{cached, stats_scope.symbolTable(), 0};
  for (size_t i = 0; i < records.size(); i++) {
    const Record& r = records[i];
    EXPECT_EQ(recordOnFilter(r.on_filter, i % 2 == 0 ? first : second, ids[r.metric],
                             r.label_values, r.value),
              envoy_dynamic_module_type_metrics_result_Success);
    EXPECT_EQ(recordOnConfig(r.on_config, *reference, ids[r.metric], r.label_values, r.value),
              envoy_dynamic_module_type_metrics_result_Success);
  }
  ASSERT_NE(cached->metricVecCache(), nullptr);
  // One entry per distinct labeled tuple so far. Unlabeled metrics never reach the cache.
  EXPECT_EQ(cached->metricVecCache()->sizeForTest(), 11);
  // A module may pass a null buffer for an empty value. Recorded first, the tuple takes a new
  // entry, and the same tuple given as an empty string then hits that entry.
  envoy_dynamic_module_type_module_buffer null_first[] = {{nullptr, 0}, {"x", 1}};
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_increment_counter(&second, ids[3], null_first,
                                                                        2, 2),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_increment_counter(
                reference.get(), ids[3], null_first, 2, 2),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(cached->metricVecCache()->sizeForTest(), 12);
  EXPECT_EQ(recordOnFilter(add, first, ids[3], {"", "x"}, 1),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(recordOnConfig(config_add, *reference, ids[3], {"", "x"}, 1),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(cached->metricVecCache()->sizeForTest(), 12);
  // Every counter and gauge of one config has a twin with the same value in the other.
  absl::flat_hash_map<std::string, uint64_t> cached_values;
  absl::flat_hash_map<std::string, uint64_t> reference_values;
  std::vector<uint64_t> c2_values;
  for (const Stats::CounterSharedPtr& counter : stats_store.counters()) {
    const std::string name = counter->name();
    if (absl::StartsWith(name, "cached.")) {
      cached_values[name.substr(strlen("cached."))] = counter->value();
      if (absl::StartsWith(name, "cached.c2.")) {
        c2_values.push_back(counter->value());
      }
    } else if (absl::StartsWith(name, "reference.")) {
      reference_values[name.substr(strlen("reference."))] = counter->value();
    }
  }
  for (const Stats::GaugeSharedPtr& gauge : stats_store.gauges()) {
    const std::string name = gauge->name();
    if (absl::StartsWith(name, "cached.")) {
      cached_values[name.substr(strlen("cached."))] = gauge->value();
    } else if (absl::StartsWith(name, "reference.")) {
      reference_values[name.substr(strlen("reference."))] = gauge->value();
    }
  }
  EXPECT_EQ(cached_values.size(), 12);
  EXPECT_EQ(cached_values, reference_values);
  // The four tuples of `c2`, with the null-buffer record counted in the empty-first one.
  std::sort(c2_values.begin(), c2_values.end());
  EXPECT_EQ(c2_values, (std::vector<uint64_t>{3, 4, 10, 101}));
  for (const char* name : {"c0", "c1.k1.x", "c1b.k1.x", "c2.k1.a.k2.bc", "c2.k1.ab.k2.c",
                           "c3.k1.p.k2.q.k3.r", "c3.k1.p.k2.q.k3.s"}) {
    EXPECT_EQ(counterValue(stats_store, absl::StrCat("cached.", name)),
              counterValue(stats_store, absl::StrCat("reference.", name)))
        << name;
  }
  EXPECT_EQ(counterValue(stats_store, "cached.c1.k1.x"), 3);
  EXPECT_EQ(counterValue(stats_store, "cached.c1b.k1.x"), 5);
  EXPECT_EQ(counterValue(stats_store, "cached.c2.k1.a.k2.bc"), 101);
  EXPECT_EQ(counterValue(stats_store, "cached.c2.k1.ab.k2.c"), 10);
  for (const char* name : {"g0", "g2.k1.a.k2.bc", "g2.k1.ab.k2.c"}) {
    EXPECT_EQ(gaugeValue(stats_store, absl::StrCat("cached.", name)),
              gaugeValue(stats_store, absl::StrCat("reference.", name)))
        << name;
  }
  EXPECT_EQ(gaugeValue(stats_store, "cached.g2.k1.a.k2.bc"), 8);
  EXPECT_EQ(gaugeValue(stats_store, "cached.g2.k1.ab.k2.c"), 40);
  for (const char* name : {"h0", "h2.k1.a.k2.bc", "h2.k1.ab.k2.c"}) {
    EXPECT_EQ(histogramValuesIfRecorded(stats_store, absl::StrCat("cached.", name)),
              histogramValuesIfRecorded(stats_store, absl::StrCat("reference.", name)))
        << name;
  }
  EXPECT_EQ(histogramValuesIfRecorded(stats_store, "cached.h2.k1.a.k2.bc"),
            (std::vector<uint64_t>{10, 30}));
}

// After the first record of a tuple, later records of it on any stream of the thread reuse the
// cached child and retain no heap bytes, where the uncached path interns every label value and
// builds the tagged name on every call. `EXPECT_MEMORY_EQ` reads the allocator's heap counter, so a
// build without allocator stats, such as a sanitizer build, compares nothing.
TEST(ABIImpl, RepeatedLabelTupleReusesOneCachedChild) {
  Stats::TestUtil::TestStore stats_store;
  Stats::TestUtil::TestScope stats_scope{"", stats_store};
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto config = std::make_shared<DynamicModuleHttpFilterConfig>(
      "some_name", "some_config", DefaultMetricsNamespace, nullptr, stats_scope, context);
  const size_t counter_id =
      defineMetric(envoy_dynamic_module_callback_http_filter_config_define_counter, *config,
                   "result", {"result", "reason"});
  const size_t gauge_id =
      defineMetric(envoy_dynamic_module_callback_http_filter_config_define_gauge, *config,
                   "inflight", {"result", "reason"});
  const std::vector<std::string> tuple = {"allow", "residual"};
  auto values = moduleBuffers(tuple);

  DynamicModuleHttpFilter first{config, stats_scope.symbolTable(), 0};
  DynamicModuleHttpFilter second{config, stats_scope.symbolTable(), 0};
  EXPECT_EQ(recordOnFilter(envoy_dynamic_module_callback_http_filter_increment_counter, first,
                           counter_id, tuple, 1),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(recordOnFilter(envoy_dynamic_module_callback_http_filter_increment_counter, second,
                           counter_id, tuple, 1),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(recordOnFilter(envoy_dynamic_module_callback_http_filter_set_gauge, second, gauge_id,
                           tuple, 1),
            envoy_dynamic_module_type_metrics_result_Success);
  ASSERT_NE(config->metricVecCache(), nullptr);
  EXPECT_EQ(config->metricVecCache()->sizeForTest(), 2);

  // The loop calls the ABI with buffers built above, so only the records themselves can hold heap
  // bytes after it.
  size_t failures = 0;
  Memory::TestUtil::MemoryTest memory_test;
  for (uint64_t i = 0; i < 100; i++) {
    DynamicModuleHttpFilter& filter = i % 2 == 0 ? first : second;
    if (envoy_dynamic_module_callback_http_filter_increment_counter(
            &filter, counter_id, values.data(), values.size(), 1) !=
        envoy_dynamic_module_type_metrics_result_Success) {
      failures++;
    }
    if (envoy_dynamic_module_callback_http_filter_set_gauge(&filter, gauge_id, values.data(),
                                                            values.size(), i) !=
        envoy_dynamic_module_type_metrics_result_Success) {
      failures++;
    }
  }
  EXPECT_MEMORY_EQ(memory_test.consumedBytes(), 0);
  EXPECT_EQ(failures, 0);
  EXPECT_EQ(config->metricVecCache()->sizeForTest(), 2);
  EXPECT_EQ(counterValue(stats_store, "dynamicmodulescustom.result.result.allow.reason.residual"),
            102);
  EXPECT_EQ(gaugeValue(stats_store, "dynamicmodulescustom.inflight.result.allow.reason.residual"),
            99);
}

// The cache object a labeled config creates on every registered thread up front, with the
// `std::make_shared` block the slot initializer allocates it in, stays within 128 bytes, since its
// maps hold no table until the first insert. A cache full of the longest keys stays within the
// bound the cap sets. The figures need tcmalloc and are skipped without it.
TEST(ABIImpl, LabeledMetricCacheMemory) {
  Stats::TestUtil::TestStore stats_store;
  Stats::Counter& counter = stats_store.counterFromString("planted");
  std::string value(ThreadLocalMetricVecCache::MaxLabelValueLength, 'v');
  char buffer[ThreadLocalMetricVecCache::MaxKeyLength];

  Memory::TestUtil::MemoryTest object_memory;
  auto cache = std::make_shared<ThreadLocalMetricVecCache>();
  const size_t object_bytes = object_memory.consumedBytes();
  EXPECT_MEMORY_LE(object_bytes, 128);

  Memory::TestUtil::MemoryTest full_memory;
  for (size_t i = 0; i < ThreadLocalMetricVecCache::MaxEntries; i++) {
    const std::string index = absl::StrCat(i);
    value.replace(0, index.size(), index);
    envoy_dynamic_module_type_module_buffer label{value.data(), value.size()};
    cache->insert(ThreadLocalMetricVecCache::makeKey(1, &label, 1, buffer), counter);
  }
  const size_t full_bytes = full_memory.consumedBytes();
  EXPECT_EQ(cache->sizeForTest(), ThreadLocalMetricVecCache::MaxEntries);
  // A fill takes 409600 bytes. The total is of the whole process, so it also holds what is
  // allocated elsewhere while the cache is filled, which was 7888 bytes at a time, up to two of
  // them in a run. The limit is above all of that.
  EXPECT_MEMORY_LE(full_bytes, 432 * 1024);
}

// A cached entry serves the record. A counter of another store, planted under a tuple's key, takes
// the record, and the config's own store never creates the tuple's counter. This needs no heap
// counter, unlike `RepeatedLabelTupleReusesOneCachedChild`.
TEST(ABIImpl, LabeledMetricCacheServesTheCachedChild) {
  Stats::TestUtil::TestStore stats_store;
  Stats::TestUtil::TestScope stats_scope{"", stats_store};
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto config = std::make_shared<DynamicModuleHttpFilterConfig>(
      "some_name", "some_config", DefaultMetricsNamespace, nullptr, stats_scope, context);
  const size_t id = defineMetric(envoy_dynamic_module_callback_http_filter_config_define_counter,
                                 *config, "requests", {"result"});
  DynamicModuleHttpFilter filter{config, stats_scope.symbolTable(), 0};
  Stats::TestUtil::TestStore other_store;
  Stats::Counter& planted = other_store.counterFromString("planted");
  ASSERT_NE(config->metricVecCache(), nullptr);
  config->metricVecCache()->insert(cacheKey(id, {"sentinel"}), planted);

  EXPECT_EQ(recordOnFilter(envoy_dynamic_module_callback_http_filter_increment_counter, filter, id,
                           {"sentinel"}, 3),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(planted.value(), 3);
  EXPECT_FALSE(
      stats_store.findCounterByString("dynamicmodulescustom.requests.result.sentinel").has_value());
}

// The key refuses an ID past four bytes and a label length past the room left, even SIZE_MAX,
// keeps apart two tuples whose values join to the same bytes, and names a null buffer and an empty
// string as the same empty value.
TEST(ABIImpl, LabeledMetricCacheKey) {
  char buffer[ThreadLocalMetricVecCache::MaxKeyLength];
  envoy_dynamic_module_type_module_buffer x{"x", 1};
  const size_t widest_id = std::numeric_limits<uint32_t>::max();
  EXPECT_TRUE(ThreadLocalMetricVecCache::makeKey(widest_id + 1, &x, 1, buffer).empty());
  EXPECT_EQ(ThreadLocalMetricVecCache::makeKey(widest_id, &x, 1, buffer).size(), 6);
  envoy_dynamic_module_type_module_buffer widest_length{"x", std::numeric_limits<size_t>::max()};
  EXPECT_TRUE(ThreadLocalMetricVecCache::makeKey(1, &widest_length, 1, buffer).empty());
  EXPECT_NE(cacheKey(1, {"x"}), cacheKey(2, {"x"}));
  EXPECT_NE(cacheKey(1, {"a", "bc"}), cacheKey(1, {"ab", "c"}));

  envoy_dynamic_module_type_module_buffer null_value{nullptr, 0};
  envoy_dynamic_module_type_module_buffer empty_value{"", 0};
  const std::string null_key(ThreadLocalMetricVecCache::makeKey(1, &null_value, 1, buffer));
  const std::string empty_key(ThreadLocalMetricVecCache::makeKey(1, &empty_value, 1, buffer));
  EXPECT_EQ(null_key.size(), 5);
  EXPECT_EQ(null_key, empty_key);
}

// Once the cache is full, a tuple it does not hold is resolved through the stats store on every
// call and still counts, while the cached tuples keep their entries.
TEST(ABIImpl, LabeledMetricCacheStopsGrowingAtItsCap) {
  Stats::TestUtil::TestStore stats_store;
  Stats::TestUtil::TestScope stats_scope{"", stats_store};
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto config = std::make_shared<DynamicModuleHttpFilterConfig>(
      "some_name", "some_config", DefaultMetricsNamespace, nullptr, stats_scope, context);
  const size_t id = defineMetric(envoy_dynamic_module_callback_http_filter_config_define_counter,
                                 *config, "requests", {"peer"});
  const size_t gauge_id = defineMetric(
      envoy_dynamic_module_callback_http_filter_config_define_gauge, *config, "inflight", {"peer"});
  const size_t histogram_id =
      defineMetric(envoy_dynamic_module_callback_http_filter_config_define_histogram, *config,
                   "latency", {"peer"});
  DynamicModuleHttpFilter filter{config, stats_scope.symbolTable(), 0};
  const RecordFilterMetricFn add = envoy_dynamic_module_callback_http_filter_increment_counter;

  // Filling the cache logs once, naming the filter, and no record past the cap logs again, whether
  // it misses, hits or misses on another metric type.
  EXPECT_LOG_CONTAINS_N_TIMES("debug", "cache of filter some_name on this thread is full", 1, {
    for (size_t i = 0; i < ThreadLocalMetricVecCache::MaxEntries; i++) {
      EXPECT_EQ(recordOnFilter(add, filter, id, {absl::StrCat("p", i)}, 1),
                envoy_dynamic_module_type_metrics_result_Success);
    }
    EXPECT_EQ(recordOnFilter(add, filter, id, {"overflow"}, 1),
              envoy_dynamic_module_type_metrics_result_Success);
    EXPECT_EQ(recordOnFilter(add, filter, id, {"overflow"}, 1),
              envoy_dynamic_module_type_metrics_result_Success);
    EXPECT_EQ(recordOnFilter(add, filter, id, {"p0"}, 1),
              envoy_dynamic_module_type_metrics_result_Success);
    // The cap spans every metric type of the config.
    EXPECT_EQ(recordOnFilter(envoy_dynamic_module_callback_http_filter_set_gauge, filter, gauge_id,
                             {"p0"}, 7),
              envoy_dynamic_module_type_metrics_result_Success);
    EXPECT_EQ(recordOnFilter(envoy_dynamic_module_callback_http_filter_record_histogram_value,
                             filter, histogram_id, {"p0"}, 9),
              envoy_dynamic_module_type_metrics_result_Success);
  });
  ASSERT_NE(config->metricVecCache(), nullptr);
  ThreadLocalMetricVecCache& cache = *config->metricVecCache();
  EXPECT_EQ(cache.sizeForTest(), ThreadLocalMetricVecCache::MaxEntries);
  EXPECT_EQ(cache.find<Stats::Counter>(cacheKey(id, {"overflow"})), nullptr);
  EXPECT_NE(cache.find<Stats::Counter>(cacheKey(id, {"p0"})), nullptr);
  EXPECT_EQ(cache.find<Stats::Gauge>(cacheKey(gauge_id, {"p0"})), nullptr);
  EXPECT_EQ(cache.find<Stats::Histogram>(cacheKey(histogram_id, {"p0"})), nullptr);
  EXPECT_EQ(counterValue(stats_store, "dynamicmodulescustom.requests.peer.overflow"), 2);
  EXPECT_EQ(counterValue(stats_store, "dynamicmodulescustom.requests.peer.p0"), 2);
  EXPECT_EQ(gaugeValue(stats_store, "dynamicmodulescustom.inflight.peer.p0"), 7);
  EXPECT_EQ(histogramValuesIfRecorded(stats_store, "dynamicmodulescustom.latency.peer.p0"),
            (std::vector<uint64_t>{9}));
}

// A tuple whose key would exceed `MaxKeyLength`, such as one that carries a long request header,
// is resolved through the stats store on every call and still counts. A tuple at the limit is
// cached. The bound applies to the whole key, so two labels that each fit can still be too long.
TEST(ABIImpl, LabeledMetricCacheSkipsTuplesWithLongKeys) {
  Stats::TestUtil::TestStore stats_store;
  Stats::TestUtil::TestScope stats_scope{"", stats_store};
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto config = std::make_shared<DynamicModuleHttpFilterConfig>(
      "some_name", "some_config", DefaultMetricsNamespace, nullptr, stats_scope, context);
  const size_t id = defineMetric(envoy_dynamic_module_callback_http_filter_config_define_counter,
                                 *config, "requests", {"agent"});
  const size_t pair_id =
      defineMetric(envoy_dynamic_module_callback_http_filter_config_define_counter, *config,
                   "pairs", {"first", "second"});
  DynamicModuleHttpFilter filter{config, stats_scope.symbolTable(), 0};
  const RecordFilterMetricFn add = envoy_dynamic_module_callback_http_filter_increment_counter;
  const size_t longest_value = ThreadLocalMetricVecCache::MaxLabelValueLength;
  // Two-label keys of 258 and 250 bytes, after the four-byte ID and the two length bytes.
  const std::vector<std::string> too_long_pair = {std::string(126, 'c'), std::string(126, 'd')};
  const std::vector<std::string> fitting_pair = {std::string(122, 'e'), std::string(122, 'f')};
  const std::string at_limit(longest_value, 'a');
  const std::string past_limit(longest_value + 1, 'b');

  for (int i = 0; i < 2; i++) {
    EXPECT_EQ(recordOnFilter(add, filter, id, {at_limit}, 1),
              envoy_dynamic_module_type_metrics_result_Success);
    EXPECT_EQ(recordOnFilter(add, filter, id, {past_limit}, 1),
              envoy_dynamic_module_type_metrics_result_Success);
    EXPECT_EQ(recordOnFilter(add, filter, pair_id, too_long_pair, 1),
              envoy_dynamic_module_type_metrics_result_Success);
    EXPECT_EQ(recordOnFilter(add, filter, pair_id, fitting_pair, 1),
              envoy_dynamic_module_type_metrics_result_Success);
  }
  ASSERT_NE(config->metricVecCache(), nullptr);
  EXPECT_EQ(config->metricVecCache()->sizeForTest(), 2);
  EXPECT_EQ(cacheKey(pair_id, too_long_pair), "");
  EXPECT_EQ(cacheKey(pair_id, fitting_pair).size(), 250);
  EXPECT_NE(config->metricVecCache()->find<Stats::Counter>(cacheKey(pair_id, fitting_pair)),
            nullptr);
  EXPECT_EQ(counterValue(stats_store, absl::StrCat("dynamicmodulescustom.pairs.first.",
                                                   too_long_pair[0], ".second.", too_long_pair[1])),
            2);
  EXPECT_EQ(counterValue(stats_store, absl::StrCat("dynamicmodulescustom.pairs.first.",
                                                   fitting_pair[0], ".second.", fitting_pair[1])),
            2);
  EXPECT_EQ(
      counterValue(stats_store, absl::StrCat("dynamicmodulescustom.requests.agent.", at_limit)), 2);
  EXPECT_EQ(
      counterValue(stats_store, absl::StrCat("dynamicmodulescustom.requests.agent.", past_limit)),
      2);
}

// Two filter configs that define the same metric get the same ID, and each config's records still
// land in its own scope, since each config holds its own cache.
TEST(ABIImpl, LabeledMetricCacheIsPerFilterConfig) {
  Stats::TestUtil::TestStore stats_store;
  Stats::TestUtil::TestScope stats_scope{"", stats_store};
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto first = std::make_shared<DynamicModuleHttpFilterConfig>("some_name", "some_config", "first",
                                                               nullptr, stats_scope, context);
  auto second = std::make_shared<DynamicModuleHttpFilterConfig>(
      "some_name", "some_config", "second", nullptr, stats_scope, context);
  const DefineMetricFn define = envoy_dynamic_module_callback_http_filter_config_define_counter;
  const size_t id = defineMetric(define, *first, "requests", {"result"});
  ASSERT_EQ(defineMetric(define, *second, "requests", {"result"}), id);

  DynamicModuleHttpFilter first_filter{first, stats_scope.symbolTable(), 0};
  DynamicModuleHttpFilter second_filter{second, stats_scope.symbolTable(), 0};
  const RecordFilterMetricFn add = envoy_dynamic_module_callback_http_filter_increment_counter;
  EXPECT_EQ(recordOnFilter(add, first_filter, id, {"allow"}, 1),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(recordOnFilter(add, second_filter, id, {"allow"}, 10),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(recordOnFilter(add, first_filter, id, {"allow"}, 1),
            envoy_dynamic_module_type_metrics_result_Success);

  EXPECT_EQ(counterValue(stats_store, "first.requests.result.allow"), 2);
  EXPECT_EQ(counterValue(stats_store, "second.requests.result.allow"), 10);
  ASSERT_NE(first->metricVecCache(), nullptr);
  ASSERT_NE(second->metricVecCache(), nullptr);
  EXPECT_EQ(first->metricVecCache()->sizeForTest(), 1);
  EXPECT_EQ(second->metricVecCache()->sizeForTest(), 1);
}

// Each registered thread keeps its own module cache for a config. The two threads record
// overlapping tuples, and each thread's cache holds only the tuples that thread recorded.
TEST(ABIImpl, LabeledMetricCacheIsPerThread) {
  TestThreadLocal thread_local_instance;
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr worker_dispatcher = api->allocateDispatcher("worker_0");
  thread_local_instance.tls().registerThread(*worker_dispatcher, false);
  std::thread worker(
      [&worker_dispatcher]() { worker_dispatcher->run(Event::Dispatcher::RunType::RunUntilExit); });
  // Stops and joins the worker even when an assertion below returns early.
  absl::Cleanup stop_worker = [&worker_dispatcher, &worker]() {
    worker_dispatcher->post([&worker_dispatcher]() { worker_dispatcher->exit(); });
    worker.join();
  };
  // Runs `fn` on the worker and waits for it to return.
  auto on_worker = [&worker_dispatcher](std::function<void()> fn) {
    absl::Notification done;
    worker_dispatcher->post([&fn, &done]() {
      fn();
      done.Notify();
    });
    done.WaitForNotification();
  };

  Stats::TestUtil::TestStore stats_store;
  Stats::TestUtil::TestScope stats_scope{"", stats_store};
  {
    NiceMock<Server::Configuration::MockServerFactoryContext> context;
    ON_CALL(context, threadLocal()).WillByDefault(testing::ReturnRef(thread_local_instance.tls()));
    auto config = std::make_shared<DynamicModuleHttpFilterConfig>(
        "some_name", "some_config", DefaultMetricsNamespace, nullptr, stats_scope, context);
    const size_t id = defineMetric(envoy_dynamic_module_callback_http_filter_config_define_counter,
                                   *config, "requests", {"result"});
    const RecordFilterMetricFn add = envoy_dynamic_module_callback_http_filter_increment_counter;
    DynamicModuleHttpFilter main_filter{config, stats_scope.symbolTable(), 0};
    auto worker_filter =
        std::make_unique<DynamicModuleHttpFilter>(config, stats_scope.symbolTable(), 1);
    // The results whose tuple a thread's cache holds.
    auto cached_results = [id](ThreadLocalMetricVecCache& cache) {
      std::vector<std::string> results;
      for (const char* result : {"allow", "deny", "error"}) {
        if (cache.find<Stats::Counter>(cacheKey(id, {result})) != nullptr) {
          results.push_back(result);
        }
      }
      return results;
    };

    size_t failures = 0;
    for (const char* result : {"allow", "allow", "deny"}) {
      if (recordOnFilter(add, main_filter, id, {result}, 1) !=
          envoy_dynamic_module_type_metrics_result_Success) {
        failures++;
      }
    }
    size_t worker_failures = 0;
    size_t worker_size = 0;
    bool worker_has_cache = false;
    std::vector<std::string> worker_results;
    on_worker([&]() {
      for (const char* result : {"allow", "error", "error"}) {
        if (recordOnFilter(add, *worker_filter, id, {result}, 10) !=
            envoy_dynamic_module_type_metrics_result_Success) {
          worker_failures++;
        }
      }
      ThreadLocalMetricVecCache* cache = config->metricVecCache();
      worker_has_cache = cache != nullptr;
      if (worker_has_cache) {
        worker_size = cache->sizeForTest();
        worker_results = cached_results(*cache);
      }
      worker_filter.reset();
    });

    EXPECT_EQ(failures, 0);
    EXPECT_EQ(worker_failures, 0);
    EXPECT_TRUE(worker_has_cache);
    EXPECT_EQ(worker_size, 2);
    EXPECT_EQ(worker_results, (std::vector<std::string>{"allow", "error"}));
    ASSERT_NE(config->metricVecCache(), nullptr);
    EXPECT_EQ(config->metricVecCache()->sizeForTest(), 2);
    EXPECT_EQ(cached_results(*config->metricVecCache()),
              (std::vector<std::string>{"allow", "deny"}));
    EXPECT_EQ(counterValue(stats_store, "dynamicmodulescustom.requests.result.allow"), 12);
    EXPECT_EQ(counterValue(stats_store, "dynamicmodulescustom.requests.result.deny"), 1);
    EXPECT_EQ(counterValue(stats_store, "dynamicmodulescustom.requests.result.error"), 20);
  }
}

// A thread's slot entry that holds no cache, as during the thread's thread local teardown, sends
// the record through the stats store, and the cache serves records again once the entry holds it.
TEST(ABIImpl, LabeledMetricCacheIgnoresAnEmptySlotEntry) {
  Stats::TestUtil::TestStore stats_store;
  Stats::TestUtil::TestScope stats_scope{"", stats_store};
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ThreadLocal::MockInstance& tls = context.thread_local_;
  auto config = std::make_shared<DynamicModuleHttpFilterConfig>(
      "some_name", "some_config", DefaultMetricsNamespace, nullptr, stats_scope, context);
  const size_t id = defineMetric(envoy_dynamic_module_callback_http_filter_config_define_counter,
                                 *config, "requests", {"result"});
  const uint32_t slot = tls.current_slot_ - 1;
  ASSERT_NE(config->metricVecCache(), nullptr);
  const ThreadLocal::ThreadLocalObjectSharedPtr cache = tls.data_[slot];
  DynamicModuleHttpFilter filter{config, stats_scope.symbolTable(), 0};
  const RecordFilterMetricFn add = envoy_dynamic_module_callback_http_filter_increment_counter;

  tls.data_[slot].reset();
  EXPECT_EQ(config->metricVecCache(), nullptr);
  EXPECT_EQ(recordOnFilter(add, filter, id, {"allow"}, 100),
            envoy_dynamic_module_type_metrics_result_Success);

  tls.data_[slot] = cache;
  ASSERT_NE(config->metricVecCache(), nullptr);
  EXPECT_EQ(config->metricVecCache()->sizeForTest(), 0);
  EXPECT_EQ(recordOnFilter(add, filter, id, {"allow"}, 1),
            envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(config->metricVecCache()->sizeForTest(), 1);
  EXPECT_EQ(counterValue(stats_store, "dynamicmodulescustom.requests.result.allow"), 101);
}

// The module's scope is not evictable, so a store eviction pass never frees a child the cache
// holds, and a record after it reaches the same counter.
TEST(ABIImpl, LabeledMetricCacheSurvivesStoreEviction) {
  Stats::SymbolTableImpl symbol_table;
  Stats::Allocator alloc(symbol_table);
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("test_thread");
  ThreadLocal::InstanceImpl tls;
  Stats::ThreadLocalStoreImpl store(alloc);
  tls.registerThread(*dispatcher, true);
  store.initializeThreading(*dispatcher, tls);
  // Shuts threading down even when an assertion below returns early.
  absl::Cleanup shutdown = [&]() {
    tls.shutdownGlobalThreading();
    store.shutdownThreading();
    tls.shutdownThread();
    dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  };
  {
    NiceMock<Server::Configuration::MockServerFactoryContext> context;
    ON_CALL(context, threadLocal()).WillByDefault(testing::ReturnRef(tls));
    auto config = std::make_shared<DynamicModuleHttpFilterConfig>(
        "some_name", "some_config", DefaultMetricsNamespace, nullptr, *store.rootScope(), context);
    const size_t id = defineMetric(envoy_dynamic_module_callback_http_filter_config_define_counter,
                                   *config, "requests", {"result"});
    DynamicModuleHttpFilter filter{config, symbol_table, 0};
    const RecordFilterMetricFn add = envoy_dynamic_module_callback_http_filter_increment_counter;
    EXPECT_EQ(recordOnFilter(add, filter, id, {"allow"}, 1),
              envoy_dynamic_module_type_metrics_result_Success);
    ASSERT_NE(config->metricVecCache(), nullptr);
    EXPECT_EQ(config->metricVecCache()->sizeForTest(), 1);

    // An evictable scope marks an unused stat on the first pass and frees it on the second.
    for (int i = 0; i < 2; i++) {
      store.evictUnused();
      dispatcher->run(Event::Dispatcher::RunType::NonBlock);
    }
    EXPECT_EQ(recordOnFilter(add, filter, id, {"allow"}, 1),
              envoy_dynamic_module_type_metrics_result_Success);
    Stats::CounterSharedPtr counter =
        TestUtility::findCounter(store, "dynamicmodulescustom.requests.result.allow");
    ASSERT_NE(counter, nullptr);
    EXPECT_EQ(counter->value(), 2);
  }
}

// A thread without thread local storage, such as one a module starts, records a labeled metric
// through the stats store and leaves the cache alone. The store here is an isolated test store,
// which keeps no thread local state of its own.
TEST(ABIImpl, LabeledMetricOnThreadWithoutThreadLocalStorageIsNotCached) {
  TestThreadLocal thread_local_instance;
  Stats::TestUtil::TestStore stats_store;
  Stats::TestUtil::TestScope stats_scope{"", stats_store};
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ON_CALL(context, threadLocal()).WillByDefault(testing::ReturnRef(thread_local_instance.tls()));
  auto config = std::make_shared<DynamicModuleHttpFilterConfig>(
      "some_name", "some_config", DefaultMetricsNamespace, nullptr, stats_scope, context);
  const size_t id = defineMetric(envoy_dynamic_module_callback_http_filter_config_define_counter,
                                 *config, "requests", {"result"});
  DynamicModuleHttpFilter filter{config, stats_scope.symbolTable(), 0};

  envoy_dynamic_module_type_metrics_result result = envoy_dynamic_module_type_metrics_result_Frozen;
  std::thread module_thread([&]() {
    result = recordOnFilter(envoy_dynamic_module_callback_http_filter_increment_counter, filter, id,
                            {"allow"}, 1);
  });
  module_thread.join();

  EXPECT_EQ(result, envoy_dynamic_module_type_metrics_result_Success);
  EXPECT_EQ(counterValue(stats_store, "dynamicmodulescustom.requests.result.allow"), 1);
  ASSERT_NE(config->metricVecCache(), nullptr);
  EXPECT_EQ(config->metricVecCache()->sizeForTest(), 0);
}

// The cache takes one thread local slot per config, once the module defines a labeled metric of any
// type, and only on the main thread, since allocating a slot anywhere else is unsafe.
TEST(ABIImpl, LabeledMetricCacheSlotAllocation) {
  Stats::TestUtil::TestStore stats_store;
  Stats::TestUtil::TestScope stats_scope{"", stats_store};
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  const DefineMetricFn counter = envoy_dynamic_module_callback_http_filter_config_define_counter;
  const DefineMetricFn gauge = envoy_dynamic_module_callback_http_filter_config_define_gauge;
  const DefineMetricFn histogram =
      envoy_dynamic_module_callback_http_filter_config_define_histogram;
  auto make_config = [&](absl::string_view metrics_namespace) {
    return std::make_shared<DynamicModuleHttpFilterConfig>(
        "some_name", "some_config", metrics_namespace, nullptr, stats_scope, context);
  };

  EXPECT_CALL(context.thread_local_, allocateSlot()).Times(0);
  auto unlabeled = make_config("unlabeled");
  defineMetric(counter, *unlabeled, "c", {});
  defineMetric(gauge, *unlabeled, "g", {});
  defineMetric(histogram, *unlabeled, "h", {});
  EXPECT_EQ(unlabeled->metricVecCache(), nullptr);

  auto off_main = make_config("off_main");
  std::thread module_thread([&]() { defineMetric(counter, *off_main, "c", {"k"}); });
  module_thread.join();
  EXPECT_EQ(off_main->metricVecCache(), nullptr);
  testing::Mock::VerifyAndClearExpectations(&context.thread_local_);

  EXPECT_CALL(context.thread_local_, allocateSlot()).Times(3);
  auto every_type = make_config("every_type");
  defineMetric(counter, *every_type, "c", {"k"});
  defineMetric(gauge, *every_type, "g", {"k"});
  defineMetric(histogram, *every_type, "h", {"k"});
  auto gauge_only = make_config("gauge_only");
  defineMetric(gauge, *gauge_only, "g", {"k"});
  auto histogram_only = make_config("histogram_only");
  defineMetric(histogram, *histogram_only, "h", {"k"});
  for (const auto& config : {every_type, gauge_only, histogram_only}) {
    ASSERT_NE(config->metricVecCache(), nullptr);
    EXPECT_EQ(config->metricVecCache()->sizeForTest(), 0);
  }
}

TEST_F(DynamicModuleHttpFilterTest, GetConcurrency) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  NiceMock<Server::MockOptions> options;
  ON_CALL(options, concurrency()).WillByDefault(testing::Return(10));
  ON_CALL(context, options()).WillByDefault(testing::ReturnRef(options));
  ScopedThreadLocalServerContextSetter setter(context);
  uint32_t concurrency = envoy_dynamic_module_callback_get_concurrency();
  EXPECT_EQ(concurrency, 10);
}

TEST_F(DynamicModuleHttpFilterTest, GetWorkerIndex) {
  uint32_t worker_index = envoy_dynamic_module_callback_http_filter_get_worker_index(filter_.get());
  EXPECT_EQ(worker_index, 3);
}

// ----------------------------- Tracing Tests -----------------------------

TEST_F(DynamicModuleHttpFilterTest, GetActiveSpanReturnsNullWhenNoSpan) {
  // When activeSpan() returns NullSpan, the callback should return nullptr.
  EXPECT_CALL(decoder_callbacks_, activeSpan())
      .WillOnce(testing::ReturnRef(Tracing::NullSpan::instance()));

  auto* span = envoy_dynamic_module_callback_http_get_active_span(filter_.get());
  EXPECT_EQ(span, nullptr);
}

TEST_F(DynamicModuleHttpFilterTest, GetActiveSpanReturnsSpan) {
  NiceMock<Tracing::MockSpan> mock_span;
  EXPECT_CALL(decoder_callbacks_, activeSpan()).WillOnce(testing::ReturnRef(mock_span));

  auto* span = envoy_dynamic_module_callback_http_get_active_span(filter_.get());
  EXPECT_NE(span, nullptr);
  EXPECT_EQ(span, &mock_span);
}

TEST_F(DynamicModuleHttpFilterTest, SpanSetTag) {
  NiceMock<Tracing::MockSpan> mock_span;
  EXPECT_CALL(decoder_callbacks_, activeSpan()).WillOnce(testing::ReturnRef(mock_span));

  std::string key = "test.key";
  std::string value = "test.value";
  EXPECT_CALL(mock_span, setTag(absl::string_view("test.key"), absl::string_view("test.value")));

  auto* span = envoy_dynamic_module_callback_http_get_active_span(filter_.get());
  ASSERT_NE(span, nullptr);

  envoy_dynamic_module_callback_http_span_set_tag(span, {key.data(), key.size()},
                                                  {value.data(), value.size()});
}

TEST_F(DynamicModuleHttpFilterTest, SpanSetTagBatch) {
  NiceMock<Tracing::MockSpan> mock_span;
  EXPECT_CALL(decoder_callbacks_, activeSpan()).WillOnce(testing::ReturnRef(mock_span));

  EXPECT_CALL(mock_span,
              setTag(absl::string_view("batch.key1"), absl::string_view("batch.value1")));
  EXPECT_CALL(mock_span,
              setTag(absl::string_view("batch.key2"), absl::string_view("batch.value2")));

  auto* span = envoy_dynamic_module_callback_http_get_active_span(filter_.get());
  ASSERT_NE(span, nullptr);

  std::string key1 = "batch.key1";
  std::string value1 = "batch.value1";
  std::string key2 = "batch.key2";
  std::string value2 = "batch.value2";
  envoy_dynamic_module_type_module_key_value_pair tags[] = {
      {key1.data(), key1.size(), value1.data(), value1.size()},
      {key2.data(), key2.size(), value2.data(), value2.size()},
  };
  envoy_dynamic_module_callback_http_span_set_tag_batch(span, tags, 2);
}

TEST_F(DynamicModuleHttpFilterTest, SpanSetTagBatchEmpty) {
  NiceMock<Tracing::MockSpan> mock_span;
  EXPECT_CALL(decoder_callbacks_, activeSpan()).WillOnce(testing::ReturnRef(mock_span));

  auto* span = envoy_dynamic_module_callback_http_get_active_span(filter_.get());
  ASSERT_NE(span, nullptr);

  envoy_dynamic_module_callback_http_span_set_tag_batch(span, nullptr, 0);
}

TEST_F(DynamicModuleHttpFilterTest, SpanSetTagBatchNullSpan) {
  envoy_dynamic_module_callback_http_span_set_tag_batch(nullptr, nullptr, 0);
}

TEST_F(DynamicModuleHttpFilterTest, SpanSetOperation) {
  NiceMock<Tracing::MockSpan> mock_span;
  EXPECT_CALL(decoder_callbacks_, activeSpan()).WillOnce(testing::ReturnRef(mock_span));

  std::string operation = "test.operation";
  EXPECT_CALL(mock_span, setOperation(absl::string_view("test.operation")));

  auto* span = envoy_dynamic_module_callback_http_get_active_span(filter_.get());
  ASSERT_NE(span, nullptr);

  envoy_dynamic_module_callback_http_span_set_operation(span, {operation.data(), operation.size()});
}

TEST_F(DynamicModuleHttpFilterTest, SpanLog) {
  NiceMock<Tracing::MockSpan> mock_span;
  EXPECT_CALL(decoder_callbacks_, activeSpan()).WillOnce(testing::ReturnRef(mock_span));

  std::string event = "test.event";
  EXPECT_CALL(mock_span, log(_, std::string("test.event")));

  auto* span = envoy_dynamic_module_callback_http_get_active_span(filter_.get());
  ASSERT_NE(span, nullptr);

  envoy_dynamic_module_callback_http_span_log(filter_.get(), span, {event.data(), event.size()});
}

TEST_F(DynamicModuleHttpFilterTest, SpanSetSampled) {
  NiceMock<Tracing::MockSpan> mock_span;
  EXPECT_CALL(decoder_callbacks_, activeSpan()).WillOnce(testing::ReturnRef(mock_span));

  EXPECT_CALL(mock_span, setSampled(true));

  auto* span = envoy_dynamic_module_callback_http_get_active_span(filter_.get());
  ASSERT_NE(span, nullptr);

  envoy_dynamic_module_callback_http_span_set_sampled(span, true);
}

TEST_F(DynamicModuleHttpFilterTest, SpanDisableLocalDecision) {
  NiceMock<Tracing::MockSpan> mock_span;
  EXPECT_CALL(decoder_callbacks_, activeSpan()).WillOnce(testing::ReturnRef(mock_span));

  EXPECT_CALL(mock_span, disableLocalDecision());

  auto* span = envoy_dynamic_module_callback_http_get_active_span(filter_.get());
  ASSERT_NE(span, nullptr);

  envoy_dynamic_module_callback_http_span_disable_local_decision(span);
}

TEST_F(DynamicModuleHttpFilterTest, SpanGetBaggage) {
  NiceMock<Tracing::MockSpan> mock_span;
  EXPECT_CALL(decoder_callbacks_, activeSpan()).WillOnce(testing::ReturnRef(mock_span));

  std::string key = "baggage.key";
  EXPECT_CALL(mock_span, getBaggage(absl::string_view("baggage.key")))
      .WillOnce(testing::Return("baggage.value"));

  auto* span = envoy_dynamic_module_callback_http_get_active_span(filter_.get());
  ASSERT_NE(span, nullptr);

  envoy_dynamic_module_type_envoy_buffer result{nullptr, 0};
  bool success =
      envoy_dynamic_module_callback_http_span_get_baggage(span, {key.data(), key.size()}, &result);
  EXPECT_TRUE(success);
  EXPECT_NE(result.ptr, nullptr);
  EXPECT_EQ(result.length, 13);
  EXPECT_EQ(std::string(result.ptr, result.length), "baggage.value");
}

TEST_F(DynamicModuleHttpFilterTest, SpanGetBaggageNotFound) {
  NiceMock<Tracing::MockSpan> mock_span;
  EXPECT_CALL(decoder_callbacks_, activeSpan()).WillOnce(testing::ReturnRef(mock_span));

  std::string key = "nonexistent";
  EXPECT_CALL(mock_span, getBaggage(absl::string_view("nonexistent")))
      .WillOnce(testing::Return(""));

  auto* span = envoy_dynamic_module_callback_http_get_active_span(filter_.get());
  ASSERT_NE(span, nullptr);

  envoy_dynamic_module_type_envoy_buffer result{nullptr, 0};
  bool success =
      envoy_dynamic_module_callback_http_span_get_baggage(span, {key.data(), key.size()}, &result);
  EXPECT_FALSE(success);
}

TEST_F(DynamicModuleHttpFilterTest, SpanSetBaggage) {
  NiceMock<Tracing::MockSpan> mock_span;
  EXPECT_CALL(decoder_callbacks_, activeSpan()).WillOnce(testing::ReturnRef(mock_span));

  std::string key = "baggage.key";
  std::string value = "baggage.value";
  EXPECT_CALL(mock_span,
              setBaggage(absl::string_view("baggage.key"), absl::string_view("baggage.value")));

  auto* span = envoy_dynamic_module_callback_http_get_active_span(filter_.get());
  ASSERT_NE(span, nullptr);

  envoy_dynamic_module_callback_http_span_set_baggage(span, {key.data(), key.size()},
                                                      {value.data(), value.size()});
}

TEST_F(DynamicModuleHttpFilterTest, SpanGetTraceId) {
  NiceMock<Tracing::MockSpan> mock_span;
  EXPECT_CALL(decoder_callbacks_, activeSpan()).WillOnce(testing::ReturnRef(mock_span));

  EXPECT_CALL(mock_span, getTraceId()).WillOnce(testing::Return("abc123def456"));

  auto* span = envoy_dynamic_module_callback_http_get_active_span(filter_.get());
  ASSERT_NE(span, nullptr);

  envoy_dynamic_module_type_envoy_buffer result{nullptr, 0};
  bool success = envoy_dynamic_module_callback_http_span_get_trace_id(span, &result);
  EXPECT_TRUE(success);
  EXPECT_NE(result.ptr, nullptr);
  EXPECT_EQ(result.length, 12);
  EXPECT_EQ(std::string(result.ptr, result.length), "abc123def456");
}

TEST_F(DynamicModuleHttpFilterTest, SpanGetTraceIdEmpty) {
  NiceMock<Tracing::MockSpan> mock_span;
  EXPECT_CALL(decoder_callbacks_, activeSpan()).WillOnce(testing::ReturnRef(mock_span));

  EXPECT_CALL(mock_span, getTraceId()).WillOnce(testing::Return(""));

  auto* span = envoy_dynamic_module_callback_http_get_active_span(filter_.get());
  ASSERT_NE(span, nullptr);

  envoy_dynamic_module_type_envoy_buffer result{nullptr, 0};
  bool success = envoy_dynamic_module_callback_http_span_get_trace_id(span, &result);
  EXPECT_FALSE(success);
}

TEST_F(DynamicModuleHttpFilterTest, SpanGetSpanId) {
  NiceMock<Tracing::MockSpan> mock_span;
  EXPECT_CALL(decoder_callbacks_, activeSpan()).WillOnce(testing::ReturnRef(mock_span));

  EXPECT_CALL(mock_span, getSpanId()).WillOnce(testing::Return("span789"));

  auto* span = envoy_dynamic_module_callback_http_get_active_span(filter_.get());
  ASSERT_NE(span, nullptr);

  envoy_dynamic_module_type_envoy_buffer result{nullptr, 0};
  bool success = envoy_dynamic_module_callback_http_span_get_span_id(span, &result);
  EXPECT_TRUE(success);
  EXPECT_NE(result.ptr, nullptr);
  EXPECT_EQ(result.length, 7);
  EXPECT_EQ(std::string(result.ptr, result.length), "span789");
}

TEST_F(DynamicModuleHttpFilterTest, SpanIsSampled) {
  NiceMock<Tracing::MockSpan> mock_span;
  EXPECT_CALL(decoder_callbacks_, activeSpan()).WillOnce(testing::ReturnRef(mock_span));

  auto* span = envoy_dynamic_module_callback_http_get_active_span(filter_.get());
  ASSERT_NE(span, nullptr);

  EXPECT_CALL(mock_span, exportedSpan()).WillOnce(testing::Return(true));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_span_is_sampled(span));
  EXPECT_CALL(mock_span, exportedSpan()).WillOnce(testing::Return(false));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_span_is_sampled(span));
}

TEST_F(DynamicModuleHttpFilterTest, SpanSpawnChild) {
  NiceMock<Tracing::MockSpan> mock_span;
  NiceMock<Tracing::MockSpan>* child_span = new NiceMock<Tracing::MockSpan>();

  EXPECT_CALL(decoder_callbacks_, activeSpan()).WillOnce(testing::ReturnRef(mock_span));
  EXPECT_CALL(mock_span, spawnChild_(_, std::string("child.operation"), _))
      .WillOnce(testing::Return(child_span));

  auto* span = envoy_dynamic_module_callback_http_get_active_span(filter_.get());
  ASSERT_NE(span, nullptr);

  std::string operation = "child.operation";
  auto* child = envoy_dynamic_module_callback_http_span_spawn_child(
      filter_.get(), span, {operation.data(), operation.size()});
  ASSERT_NE(child, nullptr);

  // Verify the child span can have operations performed on it.
  EXPECT_CALL(*child_span,
              setTag(absl::string_view("child.key"), absl::string_view("child.value")));
  std::string key = "child.key";
  std::string value = "child.value";
  envoy_dynamic_module_callback_http_span_set_tag(child, {key.data(), key.size()},
                                                  {value.data(), value.size()});

  // Finish the child span.
  EXPECT_CALL(*child_span, finishSpan());
  envoy_dynamic_module_callback_http_child_span_finish(child);
}

TEST_F(DynamicModuleHttpFilterTest, TracingCallbacksWithNullSpan) {
  // Verify all tracing callbacks handle null span gracefully.
  std::string key = "test";
  std::string value = "value";
  envoy_dynamic_module_type_envoy_buffer result{nullptr, 0};

  // These should not crash with null span.
  envoy_dynamic_module_callback_http_span_set_tag(nullptr, {key.data(), key.size()},
                                                  {value.data(), value.size()});
  envoy_dynamic_module_callback_http_span_set_operation(nullptr, {key.data(), key.size()});
  envoy_dynamic_module_callback_http_span_log(nullptr, nullptr, {key.data(), key.size()});
  envoy_dynamic_module_callback_http_span_set_sampled(nullptr, true);
  envoy_dynamic_module_callback_http_span_disable_local_decision(nullptr);
  envoy_dynamic_module_callback_http_span_set_baggage(nullptr, {key.data(), key.size()},
                                                      {value.data(), value.size()});
  EXPECT_FALSE(envoy_dynamic_module_callback_http_span_get_baggage(
      nullptr, {key.data(), key.size()}, &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_span_get_trace_id(nullptr, &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_span_get_span_id(nullptr, &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_span_is_sampled(nullptr));
  EXPECT_EQ(envoy_dynamic_module_callback_http_span_spawn_child(nullptr, nullptr,
                                                                {key.data(), key.size()}),
            nullptr);
  // Null child span finish should not crash.
  envoy_dynamic_module_callback_http_child_span_finish(nullptr);
}

TEST_F(DynamicModuleHttpFilterTest, GetActiveSpanReturnsNullWhenNoCallbacks) {
  // Create a filter without any callbacks set.
  Stats::SymbolTableImpl symbol_table;
  auto filter_no_callbacks = std::make_unique<DynamicModuleHttpFilter>(nullptr, symbol_table, 0);

  // When there are no callbacks, activeSpan() returns NullSpan, and the callback should return
  // nullptr.
  auto* span = envoy_dynamic_module_callback_http_get_active_span(filter_no_callbacks.get());
  EXPECT_EQ(span, nullptr);
}

// ----------------------------- Cluster/Upstream Tests -----------------------------

TEST_F(DynamicModuleHttpFilterTest, GetClusterNameNoCallbacks) {
  // Create a filter without any callbacks set.
  Stats::SymbolTableImpl symbol_table;
  auto filter_no_callbacks = std::make_unique<DynamicModuleHttpFilter>(nullptr, symbol_table, 0);

  envoy_dynamic_module_type_envoy_buffer result{nullptr, 0};
  EXPECT_FALSE(
      envoy_dynamic_module_callback_http_get_cluster_name(filter_no_callbacks.get(), &result));
  EXPECT_EQ(result.ptr, nullptr);
}

TEST_F(DynamicModuleHttpFilterTest, GetClusterNameNoCluster) {
  // When clusterInfo returns nullptr.
  EXPECT_CALL(decoder_callbacks_, clusterInfo())
      .WillOnce(testing::Return(OptRef<const Upstream::ClusterInfo>{}));

  envoy_dynamic_module_type_envoy_buffer result{nullptr, 0};
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_cluster_name(filter_.get(), &result));
  EXPECT_EQ(result.ptr, nullptr);
}

TEST_F(DynamicModuleHttpFilterTest, GetClusterNameSuccess) {
  std::string cluster_name = "test_cluster";
  EXPECT_CALL(*decoder_callbacks_.cluster_info_, name()).WillOnce(testing::ReturnRef(cluster_name));

  envoy_dynamic_module_type_envoy_buffer result{nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_cluster_name(filter_.get(), &result));
  EXPECT_NE(result.ptr, nullptr);
  EXPECT_EQ(result.length, cluster_name.size());
  EXPECT_EQ(std::string(result.ptr, result.length), cluster_name);
}

TEST_F(DynamicModuleHttpFilterTest, GetClusterHostCountNoCallbacks) {
  // Create a filter without any callbacks set.
  Stats::SymbolTableImpl symbol_table;
  auto filter_no_callbacks = std::make_unique<DynamicModuleHttpFilter>(nullptr, symbol_table, 0);

  size_t total = 0, healthy = 0, degraded = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_cluster_host_count(
      filter_no_callbacks.get(), 0, &total, &healthy, &degraded));
}

TEST_F(DynamicModuleHttpFilterTest, GetClusterHostCountNoCluster) {
  // When clusterInfo returns nullptr.
  EXPECT_CALL(decoder_callbacks_, clusterInfo())
      .WillOnce(testing::Return(OptRef<const Upstream::ClusterInfo>{}));

  size_t total = 0, healthy = 0, degraded = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_cluster_host_count(filter_.get(), 0, &total,
                                                                         &healthy, &degraded));
}

TEST_F(DynamicModuleHttpFilterTest, SetUpstreamOverrideHostNoCallbacks) {
  // Create a filter without any callbacks set.
  Stats::SymbolTableImpl symbol_table;
  auto filter_no_callbacks = std::make_unique<DynamicModuleHttpFilter>(nullptr, symbol_table, 0);

  std::string host = "10.0.0.1:8080";
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_upstream_override_host(
      filter_no_callbacks.get(), {host.data(), host.size()}, true));
}

TEST_F(DynamicModuleHttpFilterTest, SetUpstreamOverrideHostEmptyHost) {
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_upstream_override_host(filter_.get(),
                                                                             {nullptr, 0}, true));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_http_set_upstream_override_host(filter_.get(), {"", 0}, true));
}

TEST_F(DynamicModuleHttpFilterTest, SetUpstreamOverrideHostInvalidHost) {
  // Test with an invalid host (not an IP address).
  std::string host = "invalid-host:8080";
  EXPECT_FALSE(envoy_dynamic_module_callback_http_set_upstream_override_host(
      filter_.get(), {host.data(), host.size()}, true));
}

TEST_F(DynamicModuleHttpFilterTest, SetUpstreamOverrideHostSuccess) {
  std::string host = "10.0.0.1:8080";
  EXPECT_CALL(decoder_callbacks_, setUpstreamOverrideHost(_))
      .WillOnce([&host](Upstream::LoadBalancerContext::OverrideHost override_host) {
        EXPECT_EQ(override_host.host, host);
        EXPECT_TRUE(override_host.strict);
      });

  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_upstream_override_host(
      filter_.get(), {host.data(), host.size()}, true));
}

TEST_F(DynamicModuleHttpFilterTest, SetUpstreamOverrideHostNonStrict) {
  std::string host = "192.168.1.1:9000";
  EXPECT_CALL(decoder_callbacks_, setUpstreamOverrideHost(_))
      .WillOnce([&host](Upstream::LoadBalancerContext::OverrideHost override_host) {
        EXPECT_EQ(override_host.host, host);
        EXPECT_FALSE(override_host.strict);
      });

  EXPECT_TRUE(envoy_dynamic_module_callback_http_set_upstream_override_host(
      filter_.get(), {host.data(), host.size()}, false));
}

TEST_F(DynamicModuleHttpFilterTest, GetUpstreamConnectionId) {
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  auto upstream_info = std::make_shared<NiceMock<StreamInfo::MockUpstreamInfo>>();
  upstream_info->setUpstreamConnectionId(98765);
  EXPECT_CALL(decoder_callbacks_, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, upstreamInfo()).WillRepeatedly(testing::Return(upstream_info));

  EXPECT_EQ(98765, envoy_dynamic_module_callback_http_get_upstream_connection_id(filter_.get()));
}

TEST_F(DynamicModuleHttpFilterTest, GetUpstreamConnectionIdMissing) {
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  auto upstream_info = std::make_shared<NiceMock<StreamInfo::MockUpstreamInfo>>();
  EXPECT_CALL(decoder_callbacks_, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, upstreamInfo()).WillRepeatedly(testing::Return(upstream_info));

  EXPECT_EQ(0, envoy_dynamic_module_callback_http_get_upstream_connection_id(filter_.get()));
}

TEST_F(DynamicModuleHttpFilterTest, GetUpstreamConnectionIdNoUpstreamInfo) {
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(decoder_callbacks_, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, upstreamInfo()).WillRepeatedly(testing::Return(nullptr));

  EXPECT_EQ(0, envoy_dynamic_module_callback_http_get_upstream_connection_id(filter_.get()));
}

TEST_F(DynamicModuleHttpFilterTest, GetUpstreamConnectionAttemptsNoUpstreamInfo) {
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(decoder_callbacks_, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, upstreamInfo()).WillRepeatedly(testing::Return(nullptr));

  envoy_dynamic_module_type_envoy_buffer address{nullptr, 0};
  EXPECT_FALSE(
      envoy_dynamic_module_callback_http_get_upstream_remote_address(filter_.get(), &address));
  EXPECT_EQ(0, envoy_dynamic_module_callback_http_get_upstream_hosts_attempted_size(filter_.get()));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_http_get_upstream_hosts_attempted(filter_.get(), nullptr));
  EXPECT_EQ(0, envoy_dynamic_module_callback_http_get_upstream_connection_ids_attempted_size(
                   filter_.get()));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_upstream_connection_ids_attempted(
      filter_.get(), nullptr));
}

TEST_F(DynamicModuleHttpFilterTest, GetUpstreamConnectionAttemptsEmpty) {
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  auto upstream_info = std::make_shared<NiceMock<StreamInfo::MockUpstreamInfo>>();
  upstream_info->setUpstreamRemoteAddress(nullptr);
  EXPECT_CALL(decoder_callbacks_, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, upstreamInfo()).WillRepeatedly(testing::Return(upstream_info));

  envoy_dynamic_module_type_envoy_buffer address{nullptr, 0};
  EXPECT_FALSE(
      envoy_dynamic_module_callback_http_get_upstream_remote_address(filter_.get(), &address));
  EXPECT_EQ(0, envoy_dynamic_module_callback_http_get_upstream_hosts_attempted_size(filter_.get()));
  EXPECT_TRUE(
      envoy_dynamic_module_callback_http_get_upstream_hosts_attempted(filter_.get(), nullptr));
  EXPECT_EQ(0, envoy_dynamic_module_callback_http_get_upstream_connection_ids_attempted_size(
                   filter_.get()));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_upstream_connection_ids_attempted(
      filter_.get(), nullptr));
}

TEST_F(DynamicModuleHttpFilterTest, GetUpstreamRemoteAddressUsesConnectedSocket) {
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  auto upstream_info = std::make_shared<NiceMock<StreamInfo::MockUpstreamInfo>>();
  auto selected_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  selected_host->address_ = std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1", 443);
  upstream_info->setUpstreamHost(selected_host);
  upstream_info->setUpstreamRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.2", 8443));
  EXPECT_CALL(decoder_callbacks_, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, upstreamInfo()).WillRepeatedly(testing::Return(upstream_info));

  envoy_dynamic_module_type_envoy_buffer address{nullptr, 0};
  EXPECT_TRUE(
      envoy_dynamic_module_callback_http_get_upstream_remote_address(filter_.get(), &address));
  EXPECT_EQ("10.0.0.2:8443", std::string(address.ptr, address.length));
}

TEST_F(DynamicModuleHttpFilterTest, GetDownstreamDirectRemoteAddressIgnoresForwardedSource) {
  testing::StrictMock<StreamInfo::MockStreamInfo> stream_info;
  stream_info.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 0));
  stream_info.downstream_connection_info_provider_->setDirectRemoteAddressForTest(
      std::make_shared<Network::Address::Ipv6Instance>("2001:db8::40", 54321));
  EXPECT_CALL(decoder_callbacks_, streamInfo()).WillOnce(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, downstreamAddressProvider())
      .WillOnce(testing::ReturnRef(*stream_info.downstream_connection_info_provider_));

  envoy_dynamic_module_type_envoy_buffer address{nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_downstream_direct_remote_address(filter_.get(),
                                                                                      &address));
  EXPECT_EQ("[2001:db8::40]:54321", std::string(address.ptr, address.length));
}

TEST_F(DynamicModuleHttpFilterTest, GetDownstreamDirectRemoteAddressIpv4) {
  testing::StrictMock<StreamInfo::MockStreamInfo> stream_info;
  stream_info.downstream_connection_info_provider_->setDirectRemoteAddressForTest(
      std::make_shared<Network::Address::Ipv4Instance>("192.0.2.40", 54321));
  EXPECT_CALL(decoder_callbacks_, streamInfo()).WillOnce(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, downstreamAddressProvider())
      .WillOnce(testing::ReturnRef(*stream_info.downstream_connection_info_provider_));

  envoy_dynamic_module_type_envoy_buffer address{nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_downstream_direct_remote_address(filter_.get(),
                                                                                      &address));
  EXPECT_EQ("192.0.2.40:54321", std::string(address.ptr, address.length));
}

TEST_F(DynamicModuleHttpFilterTest, GetDownstreamDirectRemoteAddressMissing) {
  testing::StrictMock<StreamInfo::MockStreamInfo> stream_info;
  stream_info.downstream_connection_info_provider_->setDirectRemoteAddressForTest(nullptr);
  EXPECT_CALL(decoder_callbacks_, streamInfo()).WillOnce(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, downstreamAddressProvider())
      .WillOnce(testing::ReturnRef(*stream_info.downstream_connection_info_provider_));

  envoy_dynamic_module_type_envoy_buffer address{nullptr, 0};
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_downstream_direct_remote_address(
      filter_.get(), &address));
}

TEST_F(DynamicModuleHttpFilterTest, GetDownstreamDirectRemoteAddressNoStreamInfo) {
  DynamicModuleHttpFilter filter(nullptr, symbol_table_, 3);
  envoy_dynamic_module_type_envoy_buffer address{nullptr, 0};
  EXPECT_FALSE(
      envoy_dynamic_module_callback_http_get_downstream_direct_remote_address(&filter, &address));
}

TEST_F(DynamicModuleHttpFilterTest, GetUpstreamConnectionAttemptHistories) {
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  auto upstream_info = std::make_shared<NiceMock<StreamInfo::MockUpstreamInfo>>();
  auto first_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  auto missing_address_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  auto second_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  first_host->address_ = std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1", 443);
  missing_address_host->address_ = nullptr;
  second_host->address_ = std::make_shared<Network::Address::Ipv4Instance>("10.0.0.2", 8443);
  ON_CALL(*first_host, address()).WillByDefault(testing::Return(first_host->address_));
  ON_CALL(*missing_address_host, address()).WillByDefault(testing::Return(nullptr));
  ON_CALL(*second_host, address()).WillByDefault(testing::Return(second_host->address_));
  upstream_info->upstream_hosts_attempted_ = {first_host, nullptr, missing_address_host,
                                              second_host};
  upstream_info->upstream_connection_ids_attempted_ = {10, 20, 30};
  EXPECT_CALL(decoder_callbacks_, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, upstreamInfo()).WillRepeatedly(testing::Return(upstream_info));

  EXPECT_EQ(2, envoy_dynamic_module_callback_http_get_upstream_hosts_attempted_size(filter_.get()));
  envoy_dynamic_module_type_envoy_buffer hosts[2];
  EXPECT_TRUE(
      envoy_dynamic_module_callback_http_get_upstream_hosts_attempted(filter_.get(), hosts));
  EXPECT_EQ("10.0.0.1:443", std::string(hosts[0].ptr, hosts[0].length));
  EXPECT_EQ("10.0.0.2:8443", std::string(hosts[1].ptr, hosts[1].length));

  EXPECT_EQ(3, envoy_dynamic_module_callback_http_get_upstream_connection_ids_attempted_size(
                   filter_.get()));
  uint64_t connection_ids[3];
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_upstream_connection_ids_attempted(
      filter_.get(), connection_ids));
  EXPECT_EQ(10, connection_ids[0]);
  EXPECT_EQ(20, connection_ids[1]);
  EXPECT_EQ(30, connection_ids[2]);
}

// Test GetClusterHostCount with a properly configured filter and mocked cluster manager.
// This fixture creates a filter with a real config that has a mocked cluster manager.
class DynamicModuleHttpFilterWithConfigTest : public testing::Test {
public:
  void SetUp() override {
    // Set up cluster manager mock.
    EXPECT_CALL(context_, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager_));
    EXPECT_CALL(cluster_manager_, getThreadLocalCluster(_))
        .WillRepeatedly(testing::Return(&thread_local_cluster_));

    // Create a real dynamic module and filter config.
    auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
    ASSERT_OK(dynamic_module);

    auto filter_config_or_status = newDynamicModuleHttpFilterConfig(
        "test_filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
        *stats_scope_, context_);
    ASSERT_OK(filter_config_or_status);
    filter_config_ = filter_config_or_status.value();

    filter_ = std::make_unique<DynamicModuleHttpFilter>(filter_config_, symbol_table_, 0);
    filter_->initializeInModuleFilter();
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
  }

  Stats::SymbolTableImpl symbol_table_;
  Stats::IsolatedStoreImpl stats_store_;
  Stats::ScopeSharedPtr stats_scope_{stats_store_.createScope("")};
  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  Upstream::MockClusterManager cluster_manager_;
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  DynamicModuleHttpFilterConfigSharedPtr filter_config_;
  std::unique_ptr<DynamicModuleHttpFilter> filter_;
};

TEST_F(DynamicModuleHttpFilterWithConfigTest, GetClusterHostCountNoThreadLocalCluster) {
  // When getThreadLocalCluster returns nullptr for the specific cluster.
  std::string cluster_name = "test_cluster";
  EXPECT_CALL(*decoder_callbacks_.cluster_info_, name()).WillOnce(testing::ReturnRef(cluster_name));
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{cluster_name}))
      .WillOnce(testing::Return(nullptr));

  size_t total = 0, healthy = 0, degraded = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_cluster_host_count(filter_.get(), 0, &total,
                                                                         &healthy, &degraded));
}

TEST_F(DynamicModuleHttpFilterWithConfigTest, GetClusterHostCountInvalidPriority) {
  // When the priority level exceeds the available priority sets.
  std::string cluster_name = "test_cluster";
  EXPECT_CALL(*decoder_callbacks_.cluster_info_, name()).WillOnce(testing::ReturnRef(cluster_name));
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{cluster_name}))
      .WillOnce(testing::Return(&thread_local_cluster_));

  // Priority 99 should exceed available priorities.
  size_t total = 0, healthy = 0, degraded = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_http_get_cluster_host_count(filter_.get(), 99, &total,
                                                                         &healthy, &degraded));
}

TEST_F(DynamicModuleHttpFilterWithConfigTest, GetClusterHostCountSuccess) {
  std::string cluster_name = "test_cluster";
  EXPECT_CALL(*decoder_callbacks_.cluster_info_, name()).WillOnce(testing::ReturnRef(cluster_name));
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{cluster_name}))
      .WillOnce(testing::Return(&thread_local_cluster_));

  // Set up hosts in the mock host set.
  auto* mock_host_set = thread_local_cluster_.cluster_.priority_set_.getMockHostSet(0);
  // Add 5 hosts total, 3 healthy, 1 degraded.
  mock_host_set->hosts_.resize(5);
  mock_host_set->healthy_hosts_.resize(3);
  mock_host_set->degraded_hosts_.resize(1);

  size_t total = 0, healthy = 0, degraded = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_cluster_host_count(filter_.get(), 0, &total,
                                                                        &healthy, &degraded));
  EXPECT_EQ(total, 5);
  EXPECT_EQ(healthy, 3);
  EXPECT_EQ(degraded, 1);
}

TEST_F(DynamicModuleHttpFilterWithConfigTest, GetClusterHostCountNullOutputParams) {
  // Test that null output parameters are handled correctly.
  std::string cluster_name = "test_cluster";
  EXPECT_CALL(*decoder_callbacks_.cluster_info_, name())
      .WillRepeatedly(testing::ReturnRef(cluster_name));
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{cluster_name}))
      .WillRepeatedly(testing::Return(&thread_local_cluster_));

  // Set up hosts.
  auto* mock_host_set = thread_local_cluster_.cluster_.priority_set_.getMockHostSet(0);
  mock_host_set->hosts_.resize(10);
  mock_host_set->healthy_hosts_.resize(8);
  mock_host_set->degraded_hosts_.resize(2);

  // Call with nullptr for some output params - should still succeed.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_cluster_host_count(filter_.get(), 0, nullptr,
                                                                        nullptr, nullptr));

  // Call with only total.
  size_t total = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_cluster_host_count(filter_.get(), 0, &total,
                                                                        nullptr, nullptr));
  EXPECT_EQ(total, 10);
}

TEST_F(DynamicModuleHttpFilterWithConfigTest, GetClusterHostCountDifferentPriority) {
  std::string cluster_name = "test_cluster";
  EXPECT_CALL(*decoder_callbacks_.cluster_info_, name())
      .WillRepeatedly(testing::ReturnRef(cluster_name));
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{cluster_name}))
      .WillRepeatedly(testing::Return(&thread_local_cluster_));

  // Set up priority 0 with 5 hosts.
  auto* mock_host_set_0 = thread_local_cluster_.cluster_.priority_set_.getMockHostSet(0);
  mock_host_set_0->hosts_.resize(5);
  mock_host_set_0->healthy_hosts_.resize(5);
  mock_host_set_0->degraded_hosts_.resize(0);

  // Set up priority 1 with 3 hosts.
  auto* mock_host_set_1 = thread_local_cluster_.cluster_.priority_set_.getMockHostSet(1);
  mock_host_set_1->hosts_.resize(3);
  mock_host_set_1->healthy_hosts_.resize(2);
  mock_host_set_1->degraded_hosts_.resize(1);

  // Check priority 0.
  size_t total = 0, healthy = 0, degraded = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_cluster_host_count(filter_.get(), 0, &total,
                                                                        &healthy, &degraded));
  EXPECT_EQ(total, 5);
  EXPECT_EQ(healthy, 5);
  EXPECT_EQ(degraded, 0);

  // Check priority 1.
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_cluster_host_count(filter_.get(), 1, &total,
                                                                        &healthy, &degraded));
  EXPECT_EQ(total, 3);
  EXPECT_EQ(healthy, 2);
  EXPECT_EQ(degraded, 1);
}

TEST_F(DynamicModuleHttpFilterWithConfigTest, GetClusterNameWithConfig) {
  // Verify that get_cluster_name also works with the properly configured filter.
  std::string cluster_name = "my_upstream_cluster";
  EXPECT_CALL(*decoder_callbacks_.cluster_info_, name()).WillOnce(testing::ReturnRef(cluster_name));

  envoy_dynamic_module_type_envoy_buffer result{nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_http_get_cluster_name(filter_.get(), &result));
  EXPECT_NE(result.ptr, nullptr);
  EXPECT_EQ(result.length, cluster_name.size());
  EXPECT_EQ(std::string(result.ptr, result.length), cluster_name);
}

TEST_F(DynamicModuleHttpFilterTest, GetBufferLimit) {
  EXPECT_CALL(decoder_callbacks_, bufferLimit()).WillOnce(testing::Return(1024));
  uint64_t limit = envoy_dynamic_module_callback_http_get_buffer_limit(filter_.get());
  EXPECT_EQ(limit, 1024);
}

TEST_F(DynamicModuleHttpFilterTest, GetBufferLimitNoCallbacks) {
  // Test with no callbacks set.
  auto filter_no_callbacks = std::make_unique<DynamicModuleHttpFilter>(nullptr, symbol_table_, 3);
  uint64_t limit = envoy_dynamic_module_callback_http_get_buffer_limit(filter_no_callbacks.get());
  EXPECT_EQ(limit, 0);
}

TEST_F(DynamicModuleHttpFilterTest, SetBufferLimit) {
  EXPECT_CALL(decoder_callbacks_, setBufferLimit(2048));
  envoy_dynamic_module_callback_http_set_buffer_limit(filter_.get(), 2048);
}

TEST_F(DynamicModuleHttpFilterTest, SetBufferLimitNoCallbacks) {
  // Test with no callbacks set. Should not crash.
  auto filter_no_callbacks = std::make_unique<DynamicModuleHttpFilter>(nullptr, symbol_table_, 3);
  envoy_dynamic_module_callback_http_set_buffer_limit(filter_no_callbacks.get(), 2048);
}

// Lifecycle tests that exercise the ordering of setDecoderFilterCallbacks() relative to
// initializeInModuleFilter(). Each test body constructs and sequences the filter itself so it
// can pick the ordering under test.
class DynamicModuleHttpFilterLifecycleTest : public testing::Test {
public:
  void SetUp() override {
    auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
    ASSERT_OK(dynamic_module);
    auto filter_config_or_status = newDynamicModuleHttpFilterConfig(
        "test_filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
        *stats_scope_, context_);
    ASSERT_OK(filter_config_or_status);
    filter_config_ = filter_config_or_status.value();
  }

  Stats::SymbolTableImpl symbol_table_;
  Stats::IsolatedStoreImpl stats_store_;
  Stats::ScopeSharedPtr stats_scope_{stats_store_.createScope("")};
  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  DynamicModuleHttpFilterConfigSharedPtr filter_config_;
};

// Production ordering: addStreamFilter() wires callbacks before initializeInModuleFilter()
// runs. Registration must land on init, not on the setter, and the paired remove must fire on
// destroy.
TEST_F(DynamicModuleHttpFilterLifecycleTest, WatermarkRegistersAtInitAndCleanedUpAtDestroy) {
  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_, symbol_table_, 0);

  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;

  EXPECT_CALL(decoder_callbacks, addDownstreamWatermarkCallbacks(_)).Times(0);
  filter->setDecoderFilterCallbacks(decoder_callbacks);
  filter->setEncoderFilterCallbacks(encoder_callbacks);
  testing::Mock::VerifyAndClearExpectations(&decoder_callbacks);

  EXPECT_CALL(decoder_callbacks, addDownstreamWatermarkCallbacks(testing::Ref(*filter)));
  filter->initializeInModuleFilter();
  testing::Mock::VerifyAndClearExpectations(&decoder_callbacks);

  EXPECT_CALL(decoder_callbacks, removeDownstreamWatermarkCallbacks(testing::Ref(*filter)));
  filter->onDestroy();
}

// Inverted ordering used by callers that run initializeInModuleFilter() before
// setDecoderFilterCallbacks(). Registration must still land, this time on the setter side.
TEST_F(DynamicModuleHttpFilterLifecycleTest, WatermarkRegistersAtSetCallbacksWhenInitRanFirst) {
  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_, symbol_table_, 0);

  filter->initializeInModuleFilter();

  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  EXPECT_CALL(decoder_callbacks, addDownstreamWatermarkCallbacks(testing::Ref(*filter)));
  filter->setDecoderFilterCallbacks(decoder_callbacks);
  testing::Mock::VerifyAndClearExpectations(&decoder_callbacks);

  EXPECT_CALL(decoder_callbacks, removeDownstreamWatermarkCallbacks(testing::Ref(*filter)));
  filter->onDestroy();
}

// Regression for the production crash: the FilterManager synchronously replays
// onAboveWriteBufferHighWatermark() into the callback from inside
// addDownstreamWatermarkCallbacks(). The replay must only reach the filter after
// in_module_filter_ is set, so the ASSERT in onAboveWriteBufferHighWatermark holds.
TEST_F(DynamicModuleHttpFilterLifecycleTest, WatermarkSyncReplayDoesNotFireBeforeInit) {
  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_, symbol_table_, 0);

  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;

  EXPECT_CALL(decoder_callbacks, addDownstreamWatermarkCallbacks(_)).Times(0);
  filter->setDecoderFilterCallbacks(decoder_callbacks);
  filter->setEncoderFilterCallbacks(encoder_callbacks);
  testing::Mock::VerifyAndClearExpectations(&decoder_callbacks);

  EXPECT_CALL(decoder_callbacks, addDownstreamWatermarkCallbacks(testing::Ref(*filter)))
      .WillOnce(
          [](Http::DownstreamWatermarkCallbacks& cb) { cb.onAboveWriteBufferHighWatermark(); });
  filter->initializeInModuleFilter();
  testing::Mock::VerifyAndClearExpectations(&decoder_callbacks);

  EXPECT_CALL(decoder_callbacks, removeDownstreamWatermarkCallbacks(testing::Ref(*filter)));
  filter->onDestroy();
}

// onDestroy() must skip removeDownstreamWatermarkCallbacks() when registration never happened;
// the underlying remove asserts the callback was previously added.
TEST_F(DynamicModuleHttpFilterLifecycleTest,
       OnDestroySkipsRemoveWhenDecoderCallbacksSetButInitNeverRan) {
  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_, symbol_table_, 0);

  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter->setDecoderFilterCallbacks(decoder_callbacks);
  EXPECT_CALL(decoder_callbacks, removeDownstreamWatermarkCallbacks(_)).Times(0);
  filter->onDestroy();
}

// =============================================================================
// Tests for stream control callbacks.
// =============================================================================

TEST_F(DynamicModuleHttpFilterTest, ResetStreamLocalReset) {
  std::string details = "dynamic_module_reset";
  EXPECT_CALL(decoder_callbacks_, resetStream(Http::StreamResetReason::LocalReset, Eq(details)));
  envoy_dynamic_module_callback_http_filter_reset_stream(
      filter_.get(), envoy_dynamic_module_type_http_filter_stream_reset_reason_LocalReset,
      {details.data(), details.size()});
}

TEST_F(DynamicModuleHttpFilterTest, ResetStreamLocalRefusedStreamReset) {
  std::string details = "refused_stream";
  EXPECT_CALL(decoder_callbacks_,
              resetStream(Http::StreamResetReason::LocalRefusedStreamReset, Eq(details)));
  envoy_dynamic_module_callback_http_filter_reset_stream(
      filter_.get(),
      envoy_dynamic_module_type_http_filter_stream_reset_reason_LocalRefusedStreamReset,
      {details.data(), details.size()});
}

TEST_F(DynamicModuleHttpFilterTest, ResetStreamEmptyDetails) {
  EXPECT_CALL(decoder_callbacks_, resetStream(Http::StreamResetReason::LocalReset, Eq("")));
  envoy_dynamic_module_callback_http_filter_reset_stream(
      filter_.get(), envoy_dynamic_module_type_http_filter_stream_reset_reason_LocalReset,
      {nullptr, 0});
}

TEST_F(DynamicModuleHttpFilterTest, ResetStreamNoCallbacks) {
  // Create a filter without decoder callbacks set.
  auto filter_no_callbacks = std::make_unique<DynamicModuleHttpFilter>(nullptr, symbol_table_, 3);
  // Should not crash when decoder_callbacks_ is nullptr.
  envoy_dynamic_module_callback_http_filter_reset_stream(
      filter_no_callbacks.get(),
      envoy_dynamic_module_type_http_filter_stream_reset_reason_LocalReset, {nullptr, 0});
}

TEST_F(DynamicModuleHttpFilterTest, SendGoAwayAndCloseGraceful) {
  EXPECT_CALL(decoder_callbacks_, sendGoAwayAndClose(true));
  envoy_dynamic_module_callback_http_filter_send_go_away_and_close(filter_.get(), true);
}

TEST_F(DynamicModuleHttpFilterTest, SendGoAwayAndCloseImmediate) {
  EXPECT_CALL(decoder_callbacks_, sendGoAwayAndClose(false));
  envoy_dynamic_module_callback_http_filter_send_go_away_and_close(filter_.get(), false);
}

TEST_F(DynamicModuleHttpFilterTest, SendGoAwayAndCloseNoCallbacks) {
  // Create a filter without decoder callbacks set.
  auto filter_no_callbacks = std::make_unique<DynamicModuleHttpFilter>(nullptr, symbol_table_, 3);
  // Should not crash when decoder_callbacks_ is nullptr.
  envoy_dynamic_module_callback_http_filter_send_go_away_and_close(filter_no_callbacks.get(), true);
}

TEST_F(DynamicModuleHttpFilterTest, RecreateStreamNoHeaders) {
  EXPECT_CALL(decoder_callbacks_, recreateStream(nullptr)).WillOnce(testing::Return(true));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_recreate_stream(filter_.get(), nullptr, 0));
}

TEST_F(DynamicModuleHttpFilterTest, RecreateStreamWithHeaders) {
  std::list<std::pair<std::string, std::string>> headers = {{":status", "302"},
                                                            {"location", "/new-location"}};
  size_t header_count = headers.size();
  auto header_array =
      std::make_unique<envoy_dynamic_module_type_module_http_header[]>(header_count);

  size_t index = 0;
  for (const auto& [key, value] : headers) {
    header_array[index].key_length = key.size();
    header_array[index].key_ptr = const_cast<char*>(key.c_str());
    header_array[index].value_length = value.size();
    header_array[index].value_ptr = const_cast<char*>(value.c_str());
    ++index;
  }

  // The call should pass headers to recreateStream.
  EXPECT_CALL(decoder_callbacks_, recreateStream(NotNull())).WillOnce(testing::Return(true));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_recreate_stream(filter_.get(),
                                                                        header_array.get(), 2));
}

TEST_F(DynamicModuleHttpFilterTest, RecreateStreamFailure) {
  EXPECT_CALL(decoder_callbacks_, recreateStream(nullptr)).WillOnce(testing::Return(false));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_http_filter_recreate_stream(filter_.get(), nullptr, 0));
}

TEST_F(DynamicModuleHttpFilterTest, RecreateStreamNoCallbacks) {
  // Create a filter without decoder callbacks set.
  auto filter_no_callbacks = std::make_unique<DynamicModuleHttpFilter>(nullptr, symbol_table_, 3);
  // Should return false when decoder_callbacks_ is nullptr.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_recreate_stream(filter_no_callbacks.get(),
                                                                         nullptr, 0));
}

TEST_F(DynamicModuleHttpFilterTest, ClearRouteClusterCache) {
  NiceMock<Http::MockDownstreamStreamFilterCallbacks> downstream_callbacks;
  EXPECT_CALL(decoder_callbacks_, downstreamCallbacks())
      .WillOnce(
          testing::Return(makeOptRef<Http::DownstreamStreamFilterCallbacks>(downstream_callbacks)));
  EXPECT_CALL(downstream_callbacks, refreshRouteCluster());
  envoy_dynamic_module_callback_http_clear_route_cluster_cache(filter_.get());
}

TEST_F(DynamicModuleHttpFilterTest, ClearRouteClusterCacheNoDownstreamCallbacks) {
  EXPECT_CALL(decoder_callbacks_, downstreamCallbacks())
      .WillOnce(testing::Return(OptRef<Http::DownstreamStreamFilterCallbacks>{}));
  // Should not crash when downstreamCallbacks returns nullopt.
  envoy_dynamic_module_callback_http_clear_route_cluster_cache(filter_.get());
}

TEST_F(DynamicModuleHttpFilterTest, ClearRouteClusterCacheNoCallbacks) {
  // Create a filter without decoder callbacks set.
  auto filter_no_callbacks = std::make_unique<DynamicModuleHttpFilter>(nullptr, symbol_table_, 3);
  // Should not crash when decoder_callbacks_ is nullptr.
  envoy_dynamic_module_callback_http_clear_route_cluster_cache(filter_no_callbacks.get());
}

TEST_F(DynamicModuleHttpFilterTest, DrainConnectionUponCompletion) {
  EXPECT_CALL(decoder_callbacks_.stream_info_, setShouldDrainConnectionUponCompletion(true));
  envoy_dynamic_module_callback_http_drain_connection_upon_completion(filter_.get());
}

TEST_F(DynamicModuleHttpFilterTest, DrainConnectionUponCompletionNoCallbacks) {
  auto filter_no_callbacks = std::make_unique<DynamicModuleHttpFilter>(nullptr, symbol_table_, 3);
  envoy_dynamic_module_callback_http_drain_connection_upon_completion(filter_no_callbacks.get());
}

// ----------------------------- Config-Level HTTP Callout ABI Tests -----------------------------

TEST_F(DynamicModuleHttpFilterWithConfigTest, HttpFilterConfigHttpCallout_MissingRequiredHeaders) {
  const std::string cluster = "some_cluster";
  uint64_t callout_id = 0;
  // Call with no headers (nullptr, size 0) — ABI wrapper returns MissingRequiredHeaders before
  // reaching the cluster lookup.
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_http_callout(
                filter_config_.get(), &callout_id, {cluster.data(), cluster.size()}, nullptr, 0,
                {nullptr, 0}, 1000),
            envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders);
}

TEST_F(DynamicModuleHttpFilterWithConfigTest, HttpFilterConfigHttpCallout_ClusterNotFound) {
  const std::string cluster_name = "missing_cluster";
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{cluster_name}))
      .WillOnce(testing::Return(nullptr));

  char method_key[] = ":method";
  char method_val[] = "GET";
  char path_key[] = ":path";
  char path_val[] = "/";
  char host_key[] = "host";
  char host_val[] = "example.com";
  envoy_dynamic_module_type_module_http_header headers[] = {
      {method_key, strlen(method_key), method_val, strlen(method_val)},
      {path_key, strlen(path_key), path_val, strlen(path_val)},
      {host_key, strlen(host_key), host_val, strlen(host_val)},
  };
  uint64_t callout_id = 0;
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_http_callout(
                filter_config_.get(), &callout_id, {cluster_name.data(), cluster_name.size()},
                headers, 3, {nullptr, 0}, 1000),
            envoy_dynamic_module_type_http_callout_init_result_ClusterNotFound);
}

TEST_F(DynamicModuleHttpFilterWithConfigTest, HttpFilterConfigHttpCallout_Success) {
  const std::string cluster_name = "test_cluster";

  Http::AsyncClient::Callbacks* captured_callbacks = nullptr;
  NiceMock<Http::MockAsyncClientRequest> mock_request(&thread_local_cluster_.async_client_);
  EXPECT_CALL(thread_local_cluster_.async_client_, send_(_, _, _))
      .WillOnce(
          [&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& cbs,
              const Http::AsyncClient::RequestOptions& options) -> Http::AsyncClient::Request* {
            EXPECT_EQ(message->headers().Method()->value().getStringView(), "GET");
            EXPECT_EQ(message->headers().Path()->value().getStringView(), "/");
            EXPECT_EQ(message->headers().Host()->value().getStringView(), "example.com");
            EXPECT_EQ(options.timeout.value(), std::chrono::milliseconds(1000));
            // body is present: content-length must be set
            EXPECT_EQ(message->body().length(), 4u);
            EXPECT_NE(message->headers().ContentLength(), nullptr);
            EXPECT_EQ(message->headers().ContentLength()->value().getStringView(), "4");
            captured_callbacks = &cbs;
            return &mock_request;
          });

  char method_key[] = ":method";
  char method_val[] = "GET";
  char path_key[] = ":path";
  char path_val[] = "/";
  char host_key[] = "host";
  char host_val[] = "example.com";
  envoy_dynamic_module_type_module_http_header headers[] = {
      {method_key, strlen(method_key), method_val, strlen(method_val)},
      {path_key, strlen(path_key), path_val, strlen(path_val)},
      {host_key, strlen(host_key), host_val, strlen(host_val)},
  };
  char body_data[] = "body";
  uint64_t callout_id = 0;
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_http_callout(
                filter_config_.get(), &callout_id, {cluster_name.data(), cluster_name.size()},
                headers, 3, {body_data, strlen(body_data)}, 1000),
            envoy_dynamic_module_type_http_callout_init_result_Success);
  EXPECT_NE(callout_id, 0u);
  ASSERT_NE(captured_callbacks, nullptr);

  // Clean up: call onFailure to break the circular reference between the pending
  // HttpCalloutCallback and the filter config.
  captured_callbacks->onFailure(mock_request, Http::AsyncClient::FailureReason::Reset);
}

// ----------------------------- Config-Level HTTP Stream ABI Tests ----------------------------

TEST_F(DynamicModuleHttpFilterWithConfigTest,
       HttpFilterConfigStartHttpStream_MissingRequiredHeaders) {
  const std::string cluster = "some_cluster";
  uint64_t stream_id = 0;
  // Call with no headers — ABI wrapper returns MissingRequiredHeaders before cluster lookup.
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_start_http_stream(
                filter_config_.get(), &stream_id, {cluster.data(), cluster.size()}, nullptr, 0,
                {nullptr, 0}, true, 1000),
            envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders);
}

TEST_F(DynamicModuleHttpFilterWithConfigTest, HttpFilterConfigStartHttpStream_ClusterNotFound) {
  const std::string cluster_name = "missing_cluster";
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{cluster_name}))
      .WillOnce(testing::Return(nullptr));

  char method_key[] = ":method";
  char method_val[] = "GET";
  char path_key[] = ":path";
  char path_val[] = "/";
  char host_key[] = "host";
  char host_val[] = "example.com";
  envoy_dynamic_module_type_module_http_header headers[] = {
      {method_key, strlen(method_key), method_val, strlen(method_val)},
      {path_key, strlen(path_key), path_val, strlen(path_val)},
      {host_key, strlen(host_key), host_val, strlen(host_val)},
  };
  uint64_t stream_id = 0;
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_start_http_stream(
                filter_config_.get(), &stream_id, {cluster_name.data(), cluster_name.size()},
                headers, 3, {nullptr, 0}, true, 1000),
            envoy_dynamic_module_type_http_callout_init_result_ClusterNotFound);
}

TEST_F(DynamicModuleHttpFilterWithConfigTest, HttpFilterConfigStartHttpStream_Success) {
  const std::string cluster_name = "test_cluster";

  Http::AsyncClient::StreamCallbacks* captured_stream_callbacks = nullptr;
  NiceMock<Http::MockAsyncClientStream> mock_stream;
  EXPECT_CALL(thread_local_cluster_.async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& cbs,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_stream_callbacks = &cbs;
        return &mock_stream;
      });
  // No body, end_stream=true → sendHeaders(headers, true).
  EXPECT_CALL(mock_stream, sendHeaders(_, true));

  char method_key[] = ":method";
  char method_val[] = "GET";
  char path_key[] = ":path";
  char path_val[] = "/";
  char host_key[] = "host";
  char host_val[] = "example.com";
  envoy_dynamic_module_type_module_http_header headers[] = {
      {method_key, strlen(method_key), method_val, strlen(method_val)},
      {path_key, strlen(path_key), path_val, strlen(path_val)},
      {host_key, strlen(host_key), host_val, strlen(host_val)},
  };
  uint64_t stream_id = 0;
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_start_http_stream(
                filter_config_.get(), &stream_id, {cluster_name.data(), cluster_name.size()},
                headers, 3, {nullptr, 0}, true, 1000),
            envoy_dynamic_module_type_http_callout_init_result_Success);
  EXPECT_NE(stream_id, 0u);
  ASSERT_NE(captured_stream_callbacks, nullptr);

  // Clean up: call onComplete to remove the stream from http_stream_callouts_ and break
  // the circular reference. The MockDispatcher will hold the deferred deletable.
  captured_stream_callbacks->onComplete();
}

// ----------------------------- Config-Level Stream Control ABI Tests -------------------------

TEST_F(DynamicModuleHttpFilterWithConfigTest, HttpFilterConfigResetHttpStream_InvalidStream) {
  // Resetting a non-existent stream ID should be a no-op and not crash.
  envoy_dynamic_module_callback_http_filter_config_reset_http_stream(filter_config_.get(), 99999);
}

TEST_F(DynamicModuleHttpFilterWithConfigTest, HttpFilterConfigStreamSendData_InvalidStream) {
  // Sending data on a non-existent stream ID should return false.
  char data[] = "data";
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_config_stream_send_data(
      filter_config_.get(), 99999, {data, strlen(data)}, false));
}

TEST_F(DynamicModuleHttpFilterWithConfigTest, HttpFilterConfigStreamSendTrailers_InvalidStream) {
  // Sending trailers on a non-existent stream ID should return false.
  char key[] = "x-custom";
  char val[] = "value";
  envoy_dynamic_module_type_module_http_header trailers[] = {{key, strlen(key), val, strlen(val)}};
  EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_config_stream_send_trailers(
      filter_config_.get(), 99999, trailers, 1));
}

TEST_F(DynamicModuleHttpFilterWithConfigTest, HttpFilterConfigStream_SendDataAndTrailers) {
  const std::string cluster_name = "test_cluster";

  Http::AsyncClient::StreamCallbacks* captured_stream_callbacks = nullptr;
  NiceMock<Http::MockAsyncClientStream> mock_stream;
  EXPECT_CALL(thread_local_cluster_.async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& cbs,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_stream_callbacks = &cbs;
        return &mock_stream;
      });
  // end_stream=false: sendHeaders with end_stream=false (module will send body separately).
  EXPECT_CALL(mock_stream, sendHeaders(_, false));

  char method_key[] = ":method";
  char method_val[] = "POST";
  char path_key[] = ":path";
  char path_val[] = "/";
  char host_key[] = "host";
  char host_val[] = "example.com";
  envoy_dynamic_module_type_module_http_header headers[] = {
      {method_key, strlen(method_key), method_val, strlen(method_val)},
      {path_key, strlen(path_key), path_val, strlen(path_val)},
      {host_key, strlen(host_key), host_val, strlen(host_val)},
  };
  uint64_t stream_id = 0;
  EXPECT_EQ(envoy_dynamic_module_callback_http_filter_config_start_http_stream(
                filter_config_.get(), &stream_id, {cluster_name.data(), cluster_name.size()},
                headers, 3, {nullptr, 0}, false, 1000),
            envoy_dynamic_module_type_http_callout_init_result_Success);
  EXPECT_NE(stream_id, 0u);

  // Send data on the active stream.
  char data[] = "hello";
  EXPECT_CALL(mock_stream, sendData(_, false));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_config_stream_send_data(
      filter_config_.get(), stream_id, {data, strlen(data)}, false));

  // Send trailers to finish the stream.
  char trailer_key[] = "x-end";
  char trailer_val[] = "true";
  envoy_dynamic_module_type_module_http_header trailers[] = {
      {trailer_key, strlen(trailer_key), trailer_val, strlen(trailer_val)}};
  EXPECT_CALL(mock_stream, sendTrailers(_));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_config_stream_send_trailers(
      filter_config_.get(), stream_id, trailers, 1));

  // Clean up: call onComplete to remove the stream and break the circular reference.
  ASSERT_NE(captured_stream_callbacks, nullptr);
  captured_stream_callbacks->onComplete();
}

TEST(ABIImpl, ReceivedBufferedRequestBody) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  filter.setDecoderFilterCallbacks(callbacks);

  // No current body - should return false.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_received_buffered_request_body(&filter));

  Buffer::OwnedImpl current_body;
  filter.current_request_body_ = &current_body;

  // current_request_body_ set but decodingBuffer() returns a different pointer - not buffered.
  Buffer::OwnedImpl other_buffer;
  EXPECT_CALL(callbacks, decodingBuffer()).WillRepeatedly(testing::Return(&other_buffer));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_received_buffered_request_body(&filter));

  // current_request_body_ is the same as decodingBuffer() - received buffered body.
  EXPECT_CALL(callbacks, decodingBuffer()).WillRepeatedly(testing::Return(&current_body));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_received_buffered_request_body(&filter));
}

TEST(ABIImpl, ReceivedBufferedResponseBody) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter{nullptr, symbol_table, 0};
  NiceMock<Http::MockStreamEncoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  filter.setEncoderFilterCallbacks(callbacks);

  // No current body - should return false.
  EXPECT_FALSE(envoy_dynamic_module_callback_http_received_buffered_response_body(&filter));

  Buffer::OwnedImpl current_body;
  filter.current_response_body_ = &current_body;

  // current_response_body_ set but encodingBuffer() returns a different pointer - not buffered.
  Buffer::OwnedImpl other_buffer;
  EXPECT_CALL(callbacks, encodingBuffer()).WillRepeatedly(testing::Return(&other_buffer));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_received_buffered_response_body(&filter));

  // current_response_body_ is the same as encodingBuffer() - received buffered body.
  EXPECT_CALL(callbacks, encodingBuffer()).WillRepeatedly(testing::Return(&current_body));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_received_buffered_response_body(&filter));
}

// =============================================================================
// Tests for scheduler callbacks.
// =============================================================================

class DynamicModuleHttpFilterSchedulerTest : public testing::Test {
public:
  void SetUp() override {
    ON_CALL(context_, mainThreadDispatcher())
        .WillByDefault(testing::ReturnRef(main_thread_dispatcher_));
    ON_CALL(decoder_callbacks_, dispatcher())
        .WillByDefault(testing::ReturnRef(worker_thread_dispatcher_));

    auto dynamic_module = Envoy::Extensions::DynamicModules::newDynamicModule(
        testSharedObjectPath("no_op", "c"), false);
    ASSERT_OK(dynamic_module);

    auto filter_config_or_status = newDynamicModuleHttpFilterConfig(
        "test_filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
        *stats_store_.rootScope(), context_);
    ASSERT_OK(filter_config_or_status);
    filter_config_ = filter_config_or_status.value();

    filter_ = std::make_shared<DynamicModuleHttpFilter>(filter_config_, symbol_table_, 0);
    filter_->initializeInModuleFilter();
  }

  void TearDown() override { filter_.reset(); }

  void* filterPtr() { return static_cast<void*>(filter_.get()); }
  void* configPtr() { return static_cast<void*>(filter_config_.get()); }

  Stats::SymbolTableImpl symbol_table_;
  Stats::IsolatedStoreImpl stats_store_;
  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher_;
  NiceMock<Event::MockDispatcher> worker_thread_dispatcher_{"worker_0"};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  DynamicModuleHttpFilterConfigSharedPtr filter_config_;
  std::shared_ptr<DynamicModuleHttpFilter> filter_;
};

// Verifies that `commit` posts to the dispatcher cached when decoder callbacks are wired.
TEST_F(DynamicModuleHttpFilterSchedulerTest, HttpFilterSchedulerCommitPostsToWorkerDispatcher) {
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  auto* scheduler = envoy_dynamic_module_callback_http_filter_scheduler_new(filterPtr());
  ASSERT_NE(nullptr, scheduler);

  Event::PostCb captured_cb;
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });

  envoy_dynamic_module_callback_http_filter_scheduler_commit(scheduler, 123);
  ASSERT_TRUE(captured_cb);
  captured_cb();

  envoy_dynamic_module_callback_http_filter_scheduler_delete(scheduler);
}

// Verifies that `commit` is a no-op when the filter weak_ptr can no longer be locked.
TEST_F(DynamicModuleHttpFilterSchedulerTest, HttpFilterSchedulerCommitAfterFilterDestroyedIsNoOp) {
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  auto* scheduler = envoy_dynamic_module_callback_http_filter_scheduler_new(filterPtr());
  ASSERT_NE(nullptr, scheduler);

  filter_.reset();

  EXPECT_CALL(worker_thread_dispatcher_, post(_)).Times(0);
  envoy_dynamic_module_callback_http_filter_scheduler_commit(scheduler, 123);

  envoy_dynamic_module_callback_http_filter_scheduler_delete(scheduler);
}

// Verifies that `commit` is a no-op after `onDestroy()` clears the cached dispatcher.
TEST_F(DynamicModuleHttpFilterSchedulerTest, HttpFilterSchedulerCommitAfterOnDestroyIsNoOp) {
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  auto* scheduler = envoy_dynamic_module_callback_http_filter_scheduler_new(filterPtr());
  ASSERT_NE(nullptr, scheduler);

  filter_->onDestroy();

  EXPECT_CALL(worker_thread_dispatcher_, post(_)).Times(0);
  envoy_dynamic_module_callback_http_filter_scheduler_commit(scheduler, 123);

  envoy_dynamic_module_callback_http_filter_scheduler_delete(scheduler);
}

// Verifies that `commit` is a no-op when decoder callbacks have not been wired and no dispatcher
// has been cached.
TEST_F(DynamicModuleHttpFilterSchedulerTest,
       HttpFilterSchedulerCommitWithoutDecoderCallbacksIsNoOp) {
  auto* scheduler = envoy_dynamic_module_callback_http_filter_scheduler_new(filterPtr());
  ASSERT_NE(nullptr, scheduler);

  EXPECT_CALL(worker_thread_dispatcher_, post(_)).Times(0);
  envoy_dynamic_module_callback_http_filter_scheduler_commit(scheduler, 123);

  envoy_dynamic_module_callback_http_filter_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleHttpFilterSchedulerTest,
       HttpFilterSchedulerCreatedBeforeDecoderCallbacksPostsOnceCallbacksAreSet) {
  auto* scheduler = envoy_dynamic_module_callback_http_filter_scheduler_new(filterPtr());
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  EXPECT_CALL(worker_thread_dispatcher_, post(_));
  envoy_dynamic_module_callback_http_filter_scheduler_commit(scheduler, 123);

  envoy_dynamic_module_callback_http_filter_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleHttpFilterSchedulerTest, HttpFilterSchedulerCreatedAfterOnDestroyIsNoOp) {
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->onDestroy();
  auto* scheduler = envoy_dynamic_module_callback_http_filter_scheduler_new(filterPtr());
  ASSERT_NE(nullptr, scheduler);

  EXPECT_CALL(worker_thread_dispatcher_, post(_)).Times(0);
  envoy_dynamic_module_callback_http_filter_scheduler_commit(scheduler, 123);

  envoy_dynamic_module_callback_http_filter_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleHttpFilterSchedulerTest, HttpFilterSchedulerTargetIsCreatedOnFirstScheduler) {
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  EXPECT_EQ(nullptr, filter_->schedulerTargetForTest());

  auto* scheduler = envoy_dynamic_module_callback_http_filter_scheduler_new(filterPtr());
  const auto target = filter_->schedulerTargetForTest();
  ASSERT_NE(nullptr, target);
  auto* other_scheduler = envoy_dynamic_module_callback_http_filter_scheduler_new(filterPtr());
  EXPECT_EQ(target, filter_->schedulerTargetForTest());

  envoy_dynamic_module_callback_http_filter_scheduler_delete(scheduler);
  envoy_dynamic_module_callback_http_filter_scheduler_delete(other_scheduler);
}

TEST_F(DynamicModuleHttpFilterSchedulerTest, HttpFilterWithoutSchedulerHasNoTarget) {
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  filter_->onDestroy();
  EXPECT_EQ(nullptr, filter_->schedulerTargetForTest());
}

// Verifies that the config scheduler `commit` posts to the main thread dispatcher.
TEST_F(DynamicModuleHttpFilterSchedulerTest, HttpFilterConfigSchedulerCommitPostsToMainDispatcher) {
  auto* scheduler = envoy_dynamic_module_callback_http_filter_config_scheduler_new(configPtr());
  ASSERT_NE(nullptr, scheduler);

  Event::PostCb captured_cb;
  EXPECT_CALL(main_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });

  envoy_dynamic_module_callback_http_filter_config_scheduler_commit(scheduler, 456);
  ASSERT_TRUE(captured_cb);
  captured_cb();

  envoy_dynamic_module_callback_http_filter_config_scheduler_delete(scheduler);
}

// Verifies that the config scheduler `commit` is a no-op after the config has been destroyed.
TEST_F(DynamicModuleHttpFilterSchedulerTest,
       HttpFilterConfigSchedulerCommitAfterConfigDestroyedIsNoOp) {
  auto* scheduler = envoy_dynamic_module_callback_http_filter_config_scheduler_new(configPtr());
  ASSERT_NE(nullptr, scheduler);

  filter_.reset();
  filter_config_.reset();

  EXPECT_CALL(main_thread_dispatcher_, post(_)).Times(0);
  envoy_dynamic_module_callback_http_filter_config_scheduler_commit(scheduler, 456);

  envoy_dynamic_module_callback_http_filter_config_scheduler_delete(scheduler);
}

// Verifies `commit()` from a foreign thread after `onDestroy()` is a safe no-op. Run under
// `--config=tsan` to confirm no data race on `decoder_callbacks_`.
TEST_F(DynamicModuleHttpFilterSchedulerTest,
       HttpFilterSchedulerCommitFromForeignThreadAfterDestroyIsNoOp) {
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  auto* scheduler = envoy_dynamic_module_callback_http_filter_scheduler_new(filterPtr());
  ASSERT_NE(nullptr, scheduler);

  filter_->onDestroy();

  EXPECT_CALL(worker_thread_dispatcher_, post(_)).Times(0);

  std::thread foreign(
      [&]() { envoy_dynamic_module_callback_http_filter_scheduler_commit(scheduler, 999); });
  foreign.join();

  envoy_dynamic_module_callback_http_filter_scheduler_delete(scheduler);
}

// Verifies `commit()` from a foreign thread before destroy posts via the cached dispatcher.
TEST_F(DynamicModuleHttpFilterSchedulerTest,
       HttpFilterSchedulerCommitFromForeignThreadBeforeDestroyPosts) {
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  auto* scheduler = envoy_dynamic_module_callback_http_filter_scheduler_new(filterPtr());
  ASSERT_NE(nullptr, scheduler);

  Event::PostCb captured_cb;
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });

  std::thread foreign(
      [&]() { envoy_dynamic_module_callback_http_filter_scheduler_commit(scheduler, 42); });
  foreign.join();

  ASSERT_TRUE(captured_cb);
  captured_cb();

  envoy_dynamic_module_callback_http_filter_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleHttpFilterSchedulerTest, HttpFilterSchedulerDoesNotExtendFilterLifetime) {
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  auto* scheduler = envoy_dynamic_module_callback_http_filter_scheduler_new(filterPtr());
  std::weak_ptr<DynamicModuleHttpFilter> weak_filter = filter_;

  Event::PostCb captured_cb;
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });
  std::thread module_thread(
      [&]() { envoy_dynamic_module_callback_http_filter_scheduler_commit(scheduler, 7); });
  module_thread.join();
  ASSERT_TRUE(captured_cb);

  // The filter is destroyed on this thread as soon as its last reference is dropped.
  filter_.reset();
  EXPECT_TRUE(weak_filter.expired());
  captured_cb();

  envoy_dynamic_module_callback_http_filter_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleHttpFilterSchedulerTest, HttpFilterScheduledEventAfterOnDestroyIsDropped) {
  // The hook is a C function pointer, so it reaches the flag through a static.
  static bool hook_ran = false;
  hook_ran = false;
  filter_config_->on_http_filter_scheduled_ = [](envoy_dynamic_module_type_http_filter_envoy_ptr,
                                                 envoy_dynamic_module_type_http_filter_module_ptr,
                                                 uint64_t) { hook_ran = true; };
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  auto* scheduler = envoy_dynamic_module_callback_http_filter_scheduler_new(filterPtr());

  Event::PostCb captured_cb;
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });
  envoy_dynamic_module_callback_http_filter_scheduler_commit(scheduler, 7);
  ASSERT_TRUE(captured_cb);

  filter_->onDestroy();
  captured_cb();
  EXPECT_FALSE(hook_ran);

  envoy_dynamic_module_callback_http_filter_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleHttpFilterSchedulerTest, HttpFilterSchedulerCommitRacesOnDestroy) {
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  auto* scheduler = envoy_dynamic_module_callback_http_filter_scheduler_new(filterPtr());

  absl::Mutex mutex;
  std::vector<Event::PostCb> posted;
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillRepeatedly([&](Event::PostCb cb) {
    absl::MutexLock lock(mutex);
    posted.push_back(std::move(cb));
  });
  std::atomic<bool> started{false};
  std::thread module_thread([&]() {
    for (uint64_t i = 0; i < 1000; ++i) {
      envoy_dynamic_module_callback_http_filter_scheduler_commit(scheduler, i);
      started.store(true);
    }
  });
  while (!started.load()) {
  }
  filter_->onDestroy();
  filter_.reset();
  module_thread.join();
  envoy_dynamic_module_callback_http_filter_scheduler_delete(scheduler);

  // Every event posted before the teardown is dropped when it runs.
  absl::MutexLock lock(mutex);
  for (Event::PostCb& cb : posted) {
    cb();
  }
}

TEST_F(DynamicModuleHttpFilterSchedulerTest, HttpFilterConfigSchedulerDoesNotExtendConfigLifetime) {
  // The hook is a C function pointer, so it reaches the flag through a static.
  static bool hook_ran = false;
  hook_ran = false;
  filter_config_->on_http_filter_config_scheduled_ =
      [](envoy_dynamic_module_type_http_filter_config_envoy_ptr,
         envoy_dynamic_module_type_http_filter_config_module_ptr, uint64_t) { hook_ran = true; };
  auto* scheduler = envoy_dynamic_module_callback_http_filter_config_scheduler_new(configPtr());
  filter_.reset();
  std::weak_ptr<DynamicModuleHttpFilterConfig> weak_config = filter_config_;

  Event::PostCb captured_cb;
  EXPECT_CALL(main_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });
  std::thread module_thread(
      [&]() { envoy_dynamic_module_callback_http_filter_config_scheduler_commit(scheduler, 7); });
  module_thread.join();
  ASSERT_TRUE(captured_cb);

  // The config is destroyed on this thread as soon as its last reference is dropped.
  filter_config_.reset();
  EXPECT_TRUE(weak_config.expired());

  EXPECT_CALL(main_thread_dispatcher_, post(_)).Times(0);
  envoy_dynamic_module_callback_http_filter_config_scheduler_commit(scheduler, 8);
  captured_cb();
  EXPECT_FALSE(hook_ran);

  envoy_dynamic_module_callback_http_filter_config_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleHttpFilterSchedulerTest,
       HttpFilterConfigSchedulerCommitRacesConfigDestruction) {
  auto* scheduler = envoy_dynamic_module_callback_http_filter_config_scheduler_new(configPtr());
  filter_.reset();
  std::weak_ptr<DynamicModuleHttpFilterConfig> weak_config = filter_config_;

  absl::Mutex mutex;
  std::vector<Event::PostCb> posted;
  EXPECT_CALL(main_thread_dispatcher_, post(_)).WillRepeatedly([&](Event::PostCb cb) {
    absl::MutexLock lock(mutex);
    posted.push_back(std::move(cb));
  });
  std::atomic<bool> started{false};
  std::thread module_thread([&]() {
    for (uint64_t i = 0; i < 1000; ++i) {
      envoy_dynamic_module_callback_http_filter_config_scheduler_commit(scheduler, i);
      started.store(true);
    }
  });
  while (!started.load()) {
  }
  filter_config_.reset();
  EXPECT_TRUE(weak_config.expired());
  module_thread.join();
  envoy_dynamic_module_callback_http_filter_config_scheduler_delete(scheduler);

  // Every event posted before the config was destroyed is dropped when it runs.
  absl::MutexLock lock(mutex);
  for (Event::PostCb& cb : posted) {
    cb();
  }
}

} // namespace HttpFilters
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
