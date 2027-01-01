#include <cstring>
#include <functional>
#include <limits>
#include <thread>
#include <vector>

#include "envoy/extensions/transport_sockets/tls/v3/secret.pb.h"
#include "envoy/registry/registry.h"

#include "source/common/http/message_impl.h"
#include "source/common/network/utility.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/filters/http/dynamic_modules/filter.h"

#include "test/extensions/dynamic_modules/pending_task.h"
#include "test/extensions/dynamic_modules/util.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/tracing/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/mocks/upstream/thread_local_cluster.h"
#include "test/test_common/logging.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/struct_matchers.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"

using testing::_;
using testing::ElementsAre;
using testing::HasSubstr;
using testing::NotNull;

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace HttpFilters {

namespace {

using ::Envoy::StatusHelpers::HasStatusMessage;

class HttpTypedObject : public Router::StringAccessorImpl {
public:
  using Router::StringAccessorImpl::StringAccessorImpl;

  bool hasFieldSupport() const override { return true; }
  FieldType getField(absl::string_view field) const override {
    if (field == "value") {
      return asString();
    }
    if (field == "length") {
      return static_cast<int64_t>(asString().size());
    }
    if (field == "empty") {
      return absl::string_view{};
    }
    if (field == "zero") {
      return int64_t{0};
    }
    if (field == "delta") {
      return int64_t{-42};
    }
    return absl::monostate{};
  }
};

class HttpTypedObjectForSdkFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return "envoy.test.http_typed_object_for_sdk"; }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view data) const override {
    return std::make_unique<HttpTypedObject>(data);
  }
};

REGISTER_FACTORY(HttpTypedObjectForSdkFactory, StreamInfo::FilterState::ObjectFactory);

// The test hooks below replace module hooks and record how Envoy calls them.
size_t test_hook_calls = 0;
uint64_t test_hook_last_id = 0;
int test_hook_last_result = -1;

void recordTestHookCall(uint64_t id, int result) {
  test_hook_calls++;
  test_hook_last_id = id;
  test_hook_last_result = result;
}

void testHttpCalloutDone(envoy_dynamic_module_type_http_filter_envoy_ptr,
                         envoy_dynamic_module_type_http_filter_module_ptr, uint64_t callout_id,
                         envoy_dynamic_module_type_http_callout_result result,
                         envoy_dynamic_module_type_envoy_http_header*, size_t,
                         envoy_dynamic_module_type_envoy_buffer*, size_t) {
  recordTestHookCall(callout_id, result);
}

void testHttpStreamReset(envoy_dynamic_module_type_http_filter_envoy_ptr,
                         envoy_dynamic_module_type_http_filter_module_ptr, uint64_t stream_id,
                         envoy_dynamic_module_type_http_stream_reset_reason reason) {
  recordTestHookCall(stream_id, reason);
}

void testHttpConfigCalloutDone(envoy_dynamic_module_type_http_filter_config_envoy_ptr,
                               envoy_dynamic_module_type_http_filter_config_module_ptr,
                               uint64_t callout_id,
                               envoy_dynamic_module_type_http_callout_result result,
                               envoy_dynamic_module_type_envoy_http_header*, size_t,
                               envoy_dynamic_module_type_envoy_buffer*, size_t) {
  recordTestHookCall(callout_id, result);
}

void testHttpConfigStreamReset(envoy_dynamic_module_type_http_filter_config_envoy_ptr,
                               envoy_dynamic_module_type_http_filter_config_module_ptr,
                               uint64_t stream_id,
                               envoy_dynamic_module_type_http_stream_reset_reason reason) {
  recordTestHookCall(stream_id, reason);
}

// Calls every callback that sends a response, resets the stream or continues the filter chain, the
// way a module that acts on a local reply or on the end of the stream would.
bool g_recreate_stream_result = true;
bool g_append_body_result = true;

void callEveryStreamControlCallback(envoy_dynamic_module_type_http_filter_envoy_ptr filter_ptr) {
  envoy_dynamic_module_callback_http_send_response(filter_ptr, 503, nullptr, 0, {nullptr, 0},
                                                   {nullptr, 0});
  envoy_dynamic_module_callback_http_send_response_headers(filter_ptr, nullptr, 0, false);
  envoy_dynamic_module_callback_http_send_response_data(filter_ptr, {nullptr, 0}, false);
  envoy_dynamic_module_callback_http_send_response_trailers(filter_ptr, nullptr, 0);
  envoy_dynamic_module_callback_http_filter_reset_stream(
      filter_ptr, envoy_dynamic_module_type_http_filter_stream_reset_reason_LocalReset,
      {nullptr, 0});
  envoy_dynamic_module_callback_http_filter_send_go_away_and_close(filter_ptr, false);
  envoy_dynamic_module_callback_http_filter_send_go_away_and_close(filter_ptr, true);
  const bool appended_request = envoy_dynamic_module_callback_http_append_body(
      filter_ptr, envoy_dynamic_module_type_http_body_type_BufferedRequestBody, {"x", 1});
  const bool appended_response = envoy_dynamic_module_callback_http_append_body(
      filter_ptr, envoy_dynamic_module_type_http_body_type_BufferedResponseBody, {"x", 1});
  g_append_body_result = appended_request && appended_response;
  g_recreate_stream_result =
      envoy_dynamic_module_callback_http_filter_recreate_stream(filter_ptr, nullptr, 0);
  envoy_dynamic_module_callback_http_filter_continue_decoding(filter_ptr);
  envoy_dynamic_module_callback_http_filter_continue_encoding(filter_ptr);
}

envoy_dynamic_module_type_on_http_filter_local_reply_status
testLocalReplyCallsStreamControl(envoy_dynamic_module_type_http_filter_envoy_ptr filter_ptr,
                                 envoy_dynamic_module_type_http_filter_module_ptr, uint32_t,
                                 envoy_dynamic_module_type_envoy_buffer, bool) {
  callEveryStreamControlCallback(filter_ptr);
  return envoy_dynamic_module_type_on_http_filter_local_reply_status_Continue;
}

void testStreamCompleteCallsStreamControl(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_ptr,
    envoy_dynamic_module_type_http_filter_module_ptr) {
  callEveryStreamControlCallback(filter_ptr);
}

// The statuses the headers, body and trailers test hooks below return, so a test chooses what the
// module answers. resetTestHookStatuses() puts every one back to Continue.
envoy_dynamic_module_type_on_http_filter_request_headers_status test_request_headers_status =
    envoy_dynamic_module_type_on_http_filter_request_headers_status_Continue;
envoy_dynamic_module_type_on_http_filter_request_body_status test_request_body_status =
    envoy_dynamic_module_type_on_http_filter_request_body_status_Continue;
envoy_dynamic_module_type_on_http_filter_request_trailers_status test_request_trailers_status =
    envoy_dynamic_module_type_on_http_filter_request_trailers_status_Continue;
envoy_dynamic_module_type_on_http_filter_response_headers_status test_response_headers_status =
    envoy_dynamic_module_type_on_http_filter_response_headers_status_Continue;
envoy_dynamic_module_type_on_http_filter_response_body_status test_response_body_status =
    envoy_dynamic_module_type_on_http_filter_response_body_status_Continue;
envoy_dynamic_module_type_on_http_filter_response_trailers_status test_response_trailers_status =
    envoy_dynamic_module_type_on_http_filter_response_trailers_status_Continue;

void resetTestHookStatuses();

// Resets the hook statuses when a test that sets them ends, however it ends.
struct ScopedTestHookStatuses {
  ~ScopedTestHookStatuses() { resetTestHookStatuses(); }
};

void resetTestHookStatuses() {
  test_request_headers_status =
      envoy_dynamic_module_type_on_http_filter_request_headers_status_Continue;
  test_request_body_status = envoy_dynamic_module_type_on_http_filter_request_body_status_Continue;
  test_request_trailers_status =
      envoy_dynamic_module_type_on_http_filter_request_trailers_status_Continue;
  test_response_headers_status =
      envoy_dynamic_module_type_on_http_filter_response_headers_status_Continue;
  test_response_body_status =
      envoy_dynamic_module_type_on_http_filter_response_body_status_Continue;
  test_response_trailers_status =
      envoy_dynamic_module_type_on_http_filter_response_trailers_status_Continue;
}

envoy_dynamic_module_type_on_http_filter_request_headers_status
testRequestHeaders(envoy_dynamic_module_type_http_filter_envoy_ptr,
                   envoy_dynamic_module_type_http_filter_module_ptr, bool) {
  return test_request_headers_status;
}

envoy_dynamic_module_type_on_http_filter_request_body_status
testRequestBody(envoy_dynamic_module_type_http_filter_envoy_ptr,
                envoy_dynamic_module_type_http_filter_module_ptr, bool) {
  return test_request_body_status;
}

envoy_dynamic_module_type_on_http_filter_request_trailers_status
testRequestTrailers(envoy_dynamic_module_type_http_filter_envoy_ptr,
                    envoy_dynamic_module_type_http_filter_module_ptr) {
  return test_request_trailers_status;
}

envoy_dynamic_module_type_on_http_filter_response_headers_status
testResponseHeaders(envoy_dynamic_module_type_http_filter_envoy_ptr,
                    envoy_dynamic_module_type_http_filter_module_ptr, bool) {
  return test_response_headers_status;
}

envoy_dynamic_module_type_on_http_filter_response_body_status
testResponseBody(envoy_dynamic_module_type_http_filter_envoy_ptr,
                 envoy_dynamic_module_type_http_filter_module_ptr, bool) {
  return test_response_body_status;
}

envoy_dynamic_module_type_on_http_filter_response_trailers_status
testResponseTrailers(envoy_dynamic_module_type_http_filter_envoy_ptr,
                     envoy_dynamic_module_type_http_filter_module_ptr) {
  return test_response_trailers_status;
}

// Headers hooks that continue their own direction and then stop it.
envoy_dynamic_module_type_on_http_filter_request_headers_status
testRequestHeadersContinueThenStop(envoy_dynamic_module_type_http_filter_envoy_ptr filter_ptr,
                                   envoy_dynamic_module_type_http_filter_module_ptr, bool) {
  envoy_dynamic_module_callback_http_filter_continue_decoding(filter_ptr);
  return envoy_dynamic_module_type_on_http_filter_request_headers_status_StopIteration;
}

envoy_dynamic_module_type_on_http_filter_response_headers_status
testResponseHeadersContinueThenStop(envoy_dynamic_module_type_http_filter_envoy_ptr filter_ptr,
                                    envoy_dynamic_module_type_http_filter_module_ptr, bool) {
  envoy_dynamic_module_callback_http_filter_continue_encoding(filter_ptr);
  return envoy_dynamic_module_type_on_http_filter_response_headers_status_StopIteration;
}

} // namespace

INSTANTIATE_TEST_SUITE_P(LanguageTests, DynamicModuleTestLanguages, testing::Values("c", "rust"),
                         DynamicModuleTestLanguages::languageParamToTestName);

TEST_P(DynamicModuleTestLanguages, Nop) {
  const std::string filter_name = "foo";
  const std::string filter_config = "bar";

  const auto language = GetParam();
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", language), false);
  EXPECT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config,
          Envoy::Extensions::DynamicModules::HttpFilters::DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_store.createScope(""), context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_store.symbolTable(), 0);
  filter->initializeInModuleFilter();

  // The followings are mostly for coverage at the moment.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter->setDecoderFilterCallbacks(decoder_callbacks);
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;
  filter->setEncoderFilterCallbacks(encoder_callbacks);
  TestRequestHeaderMapImpl headers{{}};
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(headers, false));
  Buffer::OwnedImpl data;
  EXPECT_EQ(FilterDataStatus::Continue, filter->decodeData(data, false));
  TestRequestTrailerMapImpl trailers;
  EXPECT_EQ(FilterTrailersStatus::Continue, filter->decodeTrailers(trailers));
  MetadataMap metadata;
  EXPECT_EQ(FilterMetadataStatus::Continue, filter->decodeMetadata(metadata));
  filter->decodeComplete();
  TestResponseHeaderMapImpl response_headers{{}};
  EXPECT_EQ(Filter1xxHeadersStatus::Continue, filter->encode1xxHeaders(response_headers));
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->encodeHeaders(response_headers, false));
  EXPECT_EQ(FilterDataStatus::Continue, filter->encodeData(data, false));
  TestResponseTrailerMapImpl response_trailers;
  EXPECT_EQ(FilterTrailersStatus::Continue, filter->encodeTrailers(response_trailers));
  EXPECT_EQ(FilterMetadataStatus::Continue, filter->encodeMetadata(metadata));
  filter->encodeComplete();
  filter->onStreamComplete();
  filter->onDestroy();
}

TEST_P(DynamicModuleTestLanguages, NullInModuleFilterFailsClosed) {
  // A module whose filter constructor returns null must fail the request closed rather than call a
  // null filter. initializeInModuleFilter() is intentionally skipped so in_module_filter_ stays
  // null, which is the same state the filter is in after a failed constructor.
  const auto language = GetParam();
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", language), false);
  EXPECT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto filter_config_or_status = newDynamicModuleHttpFilterConfig(
      "foo", "bar", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
      *stats_store.createScope(""), context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_store.symbolTable(), 0);
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter->setDecoderFilterCallbacks(decoder_callbacks);
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;
  filter->setEncoderFilterCallbacks(encoder_callbacks);

  // decodeHeaders sends a 500 with the init-failed details and stops the request.
  EXPECT_CALL(decoder_callbacks,
              sendLocalReply(Code::InternalServerError, _, _, _,
                             absl::string_view("dynamic_module_filter_init_failed")));
  TestRequestHeaderMapImpl headers{{}};
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->decodeHeaders(headers, false));

  // No remaining hook calls into the null filter.
  Buffer::OwnedImpl data;
  EXPECT_EQ(FilterDataStatus::StopIterationNoBuffer, filter->decodeData(data, false));
  TestRequestTrailerMapImpl trailers;
  EXPECT_EQ(FilterTrailersStatus::StopIteration, filter->decodeTrailers(trailers));
  TestResponseHeaderMapImpl response_headers{{}};
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->encodeHeaders(response_headers, false));
  EXPECT_EQ(FilterDataStatus::Continue, filter->encodeData(data, false));
  TestResponseTrailerMapImpl response_trailers;
  EXPECT_EQ(FilterTrailersStatus::Continue, filter->encodeTrailers(response_trailers));
  filter->onStreamComplete();
  filter->onDestroy();
}

TEST_P(DynamicModuleTestLanguages, NullInModuleFilterEncodePassesThrough) {
  // A null in-module filter on the encode path passes the response through instead of calling a
  // null filter. This covers the encode guard on its own, without a prior decode local reply.
  const auto language = GetParam();
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", language), false);
  EXPECT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto filter_config_or_status = newDynamicModuleHttpFilterConfig(
      "foo", "bar", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
      *stats_store.createScope(""), context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_store.symbolTable(), 0);
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;
  filter->setEncoderFilterCallbacks(encoder_callbacks);

  TestResponseHeaderMapImpl response_headers{{}};
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->encodeHeaders(response_headers, false));
  Buffer::OwnedImpl data;
  EXPECT_EQ(FilterDataStatus::Continue, filter->encodeData(data, false));
  TestResponseTrailerMapImpl response_trailers;
  EXPECT_EQ(FilterTrailersStatus::Continue, filter->encodeTrailers(response_trailers));
  filter->onDestroy();
}

// Tests of envoy_dynamic_module_callback_http_filter_config_disable_hooks. The http_disabled_hooks
// module takes the sets of hooks to disable as its filter config and counts the calls Envoy makes
// into its hooks.
class DynamicModuleHttpDisabledHooksTest : public testing::Test {
public:
  static constexpr uint64_t EverySkippableHook =
      envoy_dynamic_module_type_http_filter_skippable_hook_RequestBody |
      envoy_dynamic_module_type_http_filter_skippable_hook_RequestTrailers |
      envoy_dynamic_module_type_http_filter_skippable_hook_ResponseBody |
      envoy_dynamic_module_type_http_filter_skippable_hook_ResponseTrailers |
      envoy_dynamic_module_type_http_filter_skippable_hook_StreamComplete |
      envoy_dynamic_module_type_http_filter_skippable_hook_ResponseHeaders;

  DynamicModuleHttpFilterConfigSharedPtr newConfig(const std::string& module_name,
                                                   const std::string& filter_config,
                                                   const std::string& language = "c") {
    auto dynamic_module = newDynamicModule(testSharedObjectPath(module_name, language), false);
    RELEASE_ASSERT(dynamic_module.ok(), std::string(dynamic_module.status().message()));
    if (module_name == "http_disabled_hooks") {
      auto skippable_calls = dynamic_module.value()->getFunctionPointer<uint64_t (*)()>(
          "http_disabled_hooks_skippable_calls");
      RELEASE_ASSERT(skippable_calls.ok(), std::string(skippable_calls.status().message()));
      skippable_calls_ = skippable_calls.value();
      auto last_disable_result = dynamic_module.value()->getFunctionPointer<bool (*)()>(
          "http_disabled_hooks_last_disable_result");
      RELEASE_ASSERT(last_disable_result.ok(), std::string(last_disable_result.status().message()));
      last_disable_result_ = last_disable_result.value();
    }
    auto config = newDynamicModuleHttpFilterConfig(
        "disabled_hooks", filter_config, DefaultMetricsNamespace, false,
        std::move(dynamic_module.value()), *stats_store_.createScope(""), context_);
    RELEASE_ASSERT(config.ok(), std::string(config.status().message()));
    return config.value();
  }

  std::shared_ptr<DynamicModuleHttpFilter>
  newFilter(const DynamicModuleHttpFilterConfigSharedPtr& config) {
    auto filter = std::make_shared<DynamicModuleHttpFilter>(config, stats_store_.symbolTable(), 0);
    filter->setDecoderFilterCallbacks(decoder_callbacks_);
    filter->setEncoderFilterCallbacks(encoder_callbacks_);
    filter->initializeInModuleFilter();
    return filter;
  }

  // Drives a stream with a body and trailers in both directions and returns the calls the module
  // saw into the hooks a configuration can disable.
  uint64_t skippableCallsOfStream(const DynamicModuleHttpFilterConfigSharedPtr& config) {
    const uint64_t before = skippable_calls_();
    auto filter = newFilter(config);
    TestRequestHeaderMapImpl request_headers{{":path", "/"}};
    EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(request_headers, false));
    Buffer::OwnedImpl request_body("request");
    EXPECT_EQ(FilterDataStatus::Continue, filter->decodeData(request_body, false));
    TestRequestTrailerMapImpl request_trailers{{"checksum", "1"}};
    EXPECT_EQ(FilterTrailersStatus::Continue, filter->decodeTrailers(request_trailers));
    TestResponseHeaderMapImpl response_headers{{":status", "200"}};
    EXPECT_EQ(FilterHeadersStatus::Continue, filter->encodeHeaders(response_headers, false));
    Buffer::OwnedImpl response_body("response");
    EXPECT_EQ(FilterDataStatus::Continue, filter->encodeData(response_body, false));
    TestResponseTrailerMapImpl response_trailers{{"checksum", "2"}};
    EXPECT_EQ(FilterTrailersStatus::Continue, filter->encodeTrailers(response_trailers));
    filter->onStreamComplete();
    const uint64_t calls = skippable_calls_() - before;
    filter->onDestroy();
    return calls;
  }

  // Makes the request headers hook, and the response headers hook unless the configuration
  // disables it, stop its direction, so a test can show what a later hook does to a stopped one.
  static void stopAtHeaders(DynamicModuleHttpFilterConfig& config) {
    config.on_http_filter_request_headers_ =
        +[](envoy_dynamic_module_type_http_filter_envoy_ptr,
            envoy_dynamic_module_type_http_filter_module_ptr, bool) {
          return envoy_dynamic_module_type_on_http_filter_request_headers_status_StopIteration;
        };
    if (config.on_http_filter_response_headers_ != nullptr) {
      config.on_http_filter_response_headers_ =
          +[](envoy_dynamic_module_type_http_filter_envoy_ptr,
              envoy_dynamic_module_type_http_filter_module_ptr, bool) {
            return envoy_dynamic_module_type_on_http_filter_response_headers_status_StopIteration;
          };
    }
  }

  // Expects every hook a configuration can disable to be resolved.
  static void expectEveryHook(const DynamicModuleHttpFilterConfig& config) {
    EXPECT_NE(nullptr, config.on_http_filter_request_body_);
    EXPECT_NE(nullptr, config.on_http_filter_request_trailers_);
    EXPECT_NE(nullptr, config.on_http_filter_response_headers_);
    EXPECT_NE(nullptr, config.on_http_filter_response_body_);
    EXPECT_NE(nullptr, config.on_http_filter_response_trailers_);
    EXPECT_NE(nullptr, config.on_http_filter_stream_complete_);
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  Stats::IsolatedStoreImpl stats_store_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  uint64_t (*skippable_calls_)() = nullptr;
  bool (*last_disable_result_)() = nullptr;
};

TEST_F(DynamicModuleHttpDisabledHooksTest, DisabledHooksAreNotCalled) {
  // A configuration that disables hooks says which when it loads.
  DynamicModuleHttpFilterConfigSharedPtr config;
  EXPECT_LOG_CONTAINS(
      "info", "dynamic module http filter config 'disabled_hooks' disables the hooks 0x3f",
      config = newConfig("http_disabled_hooks", std::to_string(EverySkippableHook)));
  EXPECT_TRUE(last_disable_result_());
  EXPECT_EQ(0U, skippableCallsOfStream(config));
  // The same module keeps every hook for a configuration that disables none of them, and says
  // nothing about it.
  EXPECT_LOG_NOT_CONTAINS("info", "disables the hooks",
                          config = newConfig("http_disabled_hooks", "0"));
  EXPECT_TRUE(last_disable_result_());
  expectEveryHook(*config);
  EXPECT_EQ(6U, skippableCallsOfStream(config));
}

// Each call adds its hooks to those of the configuration's earlier calls, and a refused call
// leaves the hooks the earlier calls disabled.
TEST_F(DynamicModuleHttpDisabledHooksTest, CallsAddUp) {
  auto config = newConfig("http_disabled_hooks", "1,2,4,8,16,32");
  EXPECT_TRUE(last_disable_result_());
  EXPECT_EQ(0U, skippableCallsOfStream(config));

  config = newConfig("http_disabled_hooks",
                     absl::StrCat(envoy_dynamic_module_type_http_filter_skippable_hook_RequestBody,
                                  ",", EverySkippableHook + 1));
  EXPECT_FALSE(last_disable_result_());
  EXPECT_EQ(nullptr, config->on_http_filter_request_body_);
  EXPECT_NE(nullptr, config->on_http_filter_request_trailers_);
  EXPECT_NE(nullptr, config->on_http_filter_response_headers_);
  EXPECT_NE(nullptr, config->on_http_filter_response_body_);
  EXPECT_NE(nullptr, config->on_http_filter_response_trailers_);
  EXPECT_NE(nullptr, config->on_http_filter_stream_complete_);
  EXPECT_EQ(5U, skippableCallsOfStream(config));
}

// A call off the main thread disables nothing, even while the configuration is created, so a
// thread of the module cannot race the factory that applies the hooks. A debug build aborts at the
// Envoy bug in a child process, so the result check runs, and the hooks check proves anything,
// only in release and coverage builds.
TEST_F(DynamicModuleHttpDisabledHooksTest, CallOffTheMainThreadDisablesNothing) {
  auto config = newConfig("http_disabled_hooks", "0");
  // Reopen the window that envoy_dynamic_module_on_http_filter_config_new holds open.
  config->hook_disabling_frozen_.store(false);
  EXPECT_ENVOY_BUG(
      {
        std::thread thread([&] {
          EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_config_disable_hooks(
              config.get(), EverySkippableHook));
        });
        thread.join();
      },
      "envoy_dynamic_module_callback_http_filter_config_disable_hooks must be called on the main "
      "thread");
  EXPECT_EQ(0U, config->disabled_hooks_);
}

// Each configuration of one module disables its own hooks, so two live configurations stay
// independent.
TEST_F(DynamicModuleHttpDisabledHooksTest, ConfigurationsOfOneModuleKeepTheirOwnHooks) {
  auto disabling = newConfig("http_disabled_hooks", std::to_string(EverySkippableHook));
  auto keeping = newConfig("http_disabled_hooks", "0");
  for (int i = 0; i < 2; ++i) {
    SCOPED_TRACE(i);
    EXPECT_EQ(0U, skippableCallsOfStream(disabling));
    EXPECT_EQ(6U, skippableCallsOfStream(keeping));
  }
}

// Once the configuration is created, a call disables nothing, so no worker sees its hooks change.
TEST_F(DynamicModuleHttpDisabledHooksTest, CallAfterTheConfigurationIsCreatedDisablesNothing) {
  auto config = newConfig("http_disabled_hooks", "0");
  EXPECT_LOG_CONTAINS("error",
                      "dynamic module http filter config 'disabled_hooks' can only disable hooks "
                      "while it is created",
                      EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_config_disable_hooks(
                          config.get(), EverySkippableHook)));
  expectEveryHook(*config);
  EXPECT_EQ(6U, skippableCallsOfStream(config));
}

TEST_F(DynamicModuleHttpDisabledHooksTest, EachHookIsDisabledOnItsOwn) {
  for (const uint64_t hook :
       {envoy_dynamic_module_type_http_filter_skippable_hook_RequestBody,
        envoy_dynamic_module_type_http_filter_skippable_hook_RequestTrailers,
        envoy_dynamic_module_type_http_filter_skippable_hook_ResponseHeaders,
        envoy_dynamic_module_type_http_filter_skippable_hook_ResponseBody,
        envoy_dynamic_module_type_http_filter_skippable_hook_ResponseTrailers,
        envoy_dynamic_module_type_http_filter_skippable_hook_StreamComplete}) {
    SCOPED_TRACE(hook);
    auto config = newConfig("http_disabled_hooks", std::to_string(hook));
    EXPECT_TRUE(last_disable_result_());
    EXPECT_EQ(hook == envoy_dynamic_module_type_http_filter_skippable_hook_RequestBody,
              config->on_http_filter_request_body_ == nullptr);
    EXPECT_EQ(hook == envoy_dynamic_module_type_http_filter_skippable_hook_RequestTrailers,
              config->on_http_filter_request_trailers_ == nullptr);
    EXPECT_EQ(hook == envoy_dynamic_module_type_http_filter_skippable_hook_ResponseHeaders,
              config->on_http_filter_response_headers_ == nullptr);
    EXPECT_EQ(hook == envoy_dynamic_module_type_http_filter_skippable_hook_ResponseBody,
              config->on_http_filter_response_body_ == nullptr);
    EXPECT_EQ(hook == envoy_dynamic_module_type_http_filter_skippable_hook_ResponseTrailers,
              config->on_http_filter_response_trailers_ == nullptr);
    EXPECT_EQ(hook == envoy_dynamic_module_type_http_filter_skippable_hook_StreamComplete,
              config->on_http_filter_stream_complete_ == nullptr);
    EXPECT_EQ(5U, skippableCallsOfStream(config));
  }
}

TEST_F(DynamicModuleHttpDisabledHooksTest, UndefinedBitDisablesNothing) {
  // A set that holds a bit this Envoy does not define disables nothing, even beside every defined
  // bit, and the call says so to the module and in the log.
  for (const uint64_t hooks :
       {EverySkippableHook | (EverySkippableHook + 1), std::numeric_limits<uint64_t>::max()}) {
    SCOPED_TRACE(hooks);
    DynamicModuleHttpFilterConfigSharedPtr config;
    EXPECT_LOG_CONTAINS("warn", "which hold a bit this Envoy does not define, so it disables none",
                        config = newConfig("http_disabled_hooks", std::to_string(hooks)));
    EXPECT_FALSE(last_disable_result_());
    expectEveryHook(*config);
    EXPECT_EQ(6U, skippableCallsOfStream(config));
  }
}

TEST_F(DynamicModuleHttpDisabledHooksTest, ModuleThatDoesNotCallKeepsEveryHook) {
  for (const char* module_name : {"no_op", "no_op_no_optional_abi"}) {
    SCOPED_TRACE(module_name);
    expectEveryHook(*newConfig(module_name, std::to_string(EverySkippableHook)));
  }
}

// The Rust SDK's EnvoyHttpFilterConfig::disable_hooks reaches Envoy, so a Rust module's
// configuration disables the hooks it names, and a value with an undefined bit, which the SDK
// passes on as is, disables nothing.
TEST_F(DynamicModuleHttpDisabledHooksTest, RustModuleDisablesTheHooksItsConfigurationNames) {
  auto disabling = newConfig("http_disabled_hooks", std::to_string(EverySkippableHook), "rust");
  EXPECT_TRUE(last_disable_result_());
  EXPECT_EQ(nullptr, disabling->on_http_filter_request_body_);
  EXPECT_EQ(nullptr, disabling->on_http_filter_request_trailers_);
  EXPECT_EQ(nullptr, disabling->on_http_filter_response_headers_);
  EXPECT_EQ(nullptr, disabling->on_http_filter_response_body_);
  EXPECT_EQ(nullptr, disabling->on_http_filter_response_trailers_);
  EXPECT_EQ(nullptr, disabling->on_http_filter_stream_complete_);
  EXPECT_EQ(0U, skippableCallsOfStream(disabling));

  for (const uint64_t hooks : {uint64_t{0}, std::numeric_limits<uint64_t>::max()}) {
    SCOPED_TRACE(hooks);
    auto keeping = newConfig("http_disabled_hooks", std::to_string(hooks), "rust");
    EXPECT_EQ(hooks == 0, last_disable_result_());
    expectEveryHook(*keeping);
    EXPECT_EQ(6U, skippableCallsOfStream(keeping));
  }
}

// A disabled hook leaves its direction continued, as a hook that returned Continue does, so a
// later continueDecoding() or continueEncoding() stays a no-op for that direction only. Both
// directions start continued, so each body and trailers case first stops them on their headers.
TEST_F(DynamicModuleHttpDisabledHooksTest, DisabledHookContinuesItsDirection) {
  // The response headers hook stays enabled here, so it can stop the response.
  auto config = newConfig(
      "http_disabled_hooks",
      std::to_string(
          EverySkippableHook &
          ~uint64_t{envoy_dynamic_module_type_http_filter_skippable_hook_ResponseHeaders}));
  stopAtHeaders(*config);
  TestRequestHeaderMapImpl request_headers{{":path", "/"}};
  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  const std::vector<std::pair<bool, std::function<void(DynamicModuleHttpFilter&)>>> cases = {
      {true,
       [](DynamicModuleHttpFilter& filter) {
         Buffer::OwnedImpl data;
         EXPECT_EQ(FilterDataStatus::Continue, filter.decodeData(data, false));
       }},
      {true,
       [](DynamicModuleHttpFilter& filter) {
         TestRequestTrailerMapImpl trailers;
         EXPECT_EQ(FilterTrailersStatus::Continue, filter.decodeTrailers(trailers));
       }},
      {false,
       [](DynamicModuleHttpFilter& filter) {
         Buffer::OwnedImpl data;
         EXPECT_EQ(FilterDataStatus::Continue, filter.encodeData(data, false));
       }},
      {false,
       [](DynamicModuleHttpFilter& filter) {
         TestResponseTrailerMapImpl trailers;
         EXPECT_EQ(FilterTrailersStatus::Continue, filter.encodeTrailers(trailers));
       }},
  };
  for (size_t i = 0; i < cases.size(); ++i) {
    SCOPED_TRACE(i);
    const bool decodes = cases[i].first;
    auto filter = newFilter(config);
    EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->decodeHeaders(request_headers, false));
    EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->encodeHeaders(response_headers, false));
    cases[i].second(*filter);
    EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(decodes ? 0 : 1);
    EXPECT_CALL(encoder_callbacks_, continueEncoding()).Times(decodes ? 1 : 0);
    filter->continueDecoding();
    filter->continueEncoding();
    filter->onDestroy();
    testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);
    testing::Mock::VerifyAndClearExpectations(&encoder_callbacks_);
  }

  // With the response headers hook disabled too, the response passes as continued, and the stopped
  // request stays resumable.
  auto headers_disabled = newConfig("http_disabled_hooks", std::to_string(EverySkippableHook));
  stopAtHeaders(*headers_disabled);
  auto filter = newFilter(headers_disabled);
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->decodeHeaders(request_headers, false));
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->encodeHeaders(response_headers, false));
  EXPECT_CALL(encoder_callbacks_, continueEncoding()).Times(0);
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  filter->continueEncoding();
  filter->continueDecoding();
  filter->onDestroy();
}

// A disabled stream complete hook still marks the stream completed, so a module call that would
// send, reset or continue the stream afterwards, such as one from a callout that ends later, is
// dropped as it is when the hook runs.
TEST_F(DynamicModuleHttpDisabledHooksTest, DisabledStreamCompleteStillCompletesTheStream) {
  for (const uint64_t hooks :
       {uint64_t{0},
        uint64_t{envoy_dynamic_module_type_http_filter_skippable_hook_StreamComplete}}) {
    SCOPED_TRACE(hooks);
    auto filter = newFilter(newConfig("http_disabled_hooks", std::to_string(hooks)));
    EXPECT_FALSE(filter->streamControlBlocked("reset"));
    filter->onStreamComplete();
    EXPECT_TRUE(filter->streamControlBlocked("reset"));
    filter->onDestroy();
  }
}

// The scope that releases the getter scratch wraps only a call into the module, so a disabled hook
// does no scope work, and a called hook still releases what a getter left outside a hook.
TEST_F(DynamicModuleHttpDisabledHooksTest, HookScopeWrapsOnlyTheCall) {
  for (const uint64_t disabled_hooks : {uint64_t{0}, EverySkippableHook}) {
    SCOPED_TRACE(disabled_hooks);
    auto filter = newFilter(newConfig("http_disabled_hooks", std::to_string(disabled_hooks)));
    Buffer::OwnedImpl data;
    TestRequestTrailerMapImpl request_trailers;
    TestResponseHeaderMapImpl response_headers{{":status", "200"}};
    TestResponseTrailerMapImpl response_trailers;
    const std::vector<std::function<void()>> hooks = {
        [&] { filter->decodeData(data, false); },
        [&] { filter->decodeTrailers(request_trailers); },
        [&] { filter->encodeHeaders(response_headers, false); },
        [&] { filter->encodeData(data, false); },
        [&] { filter->encodeTrailers(response_trailers); },
        [&] { filter->onStreamComplete(); },
    };
    for (size_t i = 0; i < hooks.size(); ++i) {
      SCOPED_TRACE(i);
      filter->filter_state_scratch_.clear();
      filter->filter_state_scratch_.push_back("left by a getter outside a hook");
      hooks[i]();
      EXPECT_EQ(disabled_hooks == 0 ? 0U : 1U, filter->filterStateScratchSizeForTest());
    }
    filter->onDestroy();
  }
}

// A filter whose module failed to create it still fails the request closed, and the response of a
// local reply the module sent passes through.
TEST_F(DynamicModuleHttpDisabledHooksTest, EarlierGuardsWinOverDisabledHooks) {
  auto config = newConfig("http_disabled_hooks", std::to_string(EverySkippableHook));
  {
    auto filter = std::make_shared<DynamicModuleHttpFilter>(config, stats_store_.symbolTable(), 0);
    filter->setDecoderFilterCallbacks(decoder_callbacks_);
    Buffer::OwnedImpl data;
    EXPECT_EQ(FilterDataStatus::StopIterationNoBuffer, filter->decodeData(data, false));
    TestRequestTrailerMapImpl trailers;
    EXPECT_EQ(FilterTrailersStatus::StopIteration, filter->decodeTrailers(trailers));
    filter->onDestroy();
  }
  {
    // A configuration that disables nothing still never calls a hook of a filter the module failed
    // to create.
    auto keeping_config = newConfig("http_disabled_hooks", "0");
    const uint64_t before = skippable_calls_();
    auto filter =
        std::make_shared<DynamicModuleHttpFilter>(keeping_config, stats_store_.symbolTable(), 0);
    filter->setDecoderFilterCallbacks(decoder_callbacks_);
    Buffer::OwnedImpl data;
    EXPECT_EQ(FilterDataStatus::StopIterationNoBuffer, filter->decodeData(data, false));
    TestRequestTrailerMapImpl request_trailers;
    EXPECT_EQ(FilterTrailersStatus::StopIteration, filter->decodeTrailers(request_trailers));
    TestResponseHeaderMapImpl response_headers{{":status", "200"}};
    EXPECT_EQ(FilterHeadersStatus::Continue, filter->encodeHeaders(response_headers, false));
    EXPECT_EQ(FilterDataStatus::Continue, filter->encodeData(data, false));
    TestResponseTrailerMapImpl response_trailers;
    EXPECT_EQ(FilterTrailersStatus::Continue, filter->encodeTrailers(response_trailers));
    filter->onStreamComplete();
    EXPECT_EQ(before, skippable_calls_());
    filter->onDestroy();
  }
  {
    auto filter = newFilter(config);
    filter->sendLocalReply(Code::Forbidden, "", nullptr, std::nullopt, "denied");
    TestResponseHeaderMapImpl headers{{":status", "403"}};
    EXPECT_EQ(FilterHeadersStatus::Continue, filter->encodeHeaders(headers, false));
    Buffer::OwnedImpl data;
    EXPECT_EQ(FilterDataStatus::Continue, filter->encodeData(data, false));
    TestResponseTrailerMapImpl trailers;
    EXPECT_EQ(FilterTrailersStatus::Continue, filter->encodeTrailers(trailers));
    filter->onDestroy();
  }
}

// Tests of envoy_dynamic_module_callback_http_filter_config_enable_upstream_watermark. The
// http_upstream_watermark module enables the upstream watermark hooks for each `enable` in its
// filter config and counts the calls Envoy makes into them.
class DynamicModuleHttpUpstreamWatermarkTest : public testing::Test {
public:
  template <typename T>
  static T moduleFunction(const DynamicModulePtr& module, const std::string& name) {
    auto function = module->getFunctionPointer<T>(name);
    RELEASE_ASSERT(function.ok(), std::string(function.status().message()));
    return function.value();
  }

  DynamicModuleHttpFilterConfigSharedPtr newConfig(const std::string& module_name,
                                                   const std::string& filter_config) {
    auto dynamic_module = newDynamicModule(testSharedObjectPath(module_name, "c"), false);
    RELEASE_ASSERT(dynamic_module.ok(), std::string(dynamic_module.status().message()));
    if (module_name == "http_upstream_watermark" ||
        module_name == "http_upstream_watermark_high_only") {
      high_calls_ = moduleFunction<uint64_t (*)()>(dynamic_module.value(),
                                                   "http_upstream_watermark_high_calls");
      low_calls_ = moduleFunction<uint64_t (*)()>(dynamic_module.value(),
                                                  "http_upstream_watermark_low_calls");
      last_enable_result_ = moduleFunction<bool (*)()>(
          dynamic_module.value(), "http_upstream_watermark_last_enable_result");
    }
    auto config = newDynamicModuleHttpFilterConfig(
        "upstream_watermark", filter_config, DefaultMetricsNamespace, false,
        std::move(dynamic_module.value()), *stats_store_.createScope(""), context_);
    RELEASE_ASSERT(config.ok(), std::string(config.status().message()));
    return config.value();
  }

  static void expectNoUpstreamHooks(const DynamicModuleHttpFilterConfig& config) {
    EXPECT_EQ(nullptr, config.on_http_filter_upstream_above_write_buffer_high_watermark_);
    EXPECT_EQ(nullptr, config.on_http_filter_upstream_below_write_buffer_low_watermark_);
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  Stats::IsolatedStoreImpl stats_store_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  uint64_t (*high_calls_)() = nullptr;
  uint64_t (*low_calls_)() = nullptr;
  bool (*last_enable_result_)() = nullptr;
};

// A filter of an enabling configuration subscribes once the in-module filter exists, the hooks
// reach the module, and the filter unsubscribes when it is destroyed. The inject tests below show
// that an injection from inside the hooks is dropped.
TEST_F(DynamicModuleHttpUpstreamWatermarkTest, EnabledHooksReachTheModule) {
  DynamicModuleHttpFilterConfigSharedPtr config;
  EXPECT_LOG_CONTAINS(
      "info",
      "dynamic module http filter config 'upstream_watermark' enables the upstream watermark hooks",
      config = newConfig("http_upstream_watermark", "enable"));
  EXPECT_TRUE(last_enable_result_());
  EXPECT_NE(nullptr, config->on_http_filter_upstream_above_write_buffer_high_watermark_);
  EXPECT_NE(nullptr, config->on_http_filter_upstream_below_write_buffer_low_watermark_);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(config, stats_store_.symbolTable(), 0);
  EXPECT_CALL(decoder_callbacks_, addUpstreamWatermarkCallbacks(_)).Times(0);
  filter->setDecoderFilterCallbacks(decoder_callbacks_);
  filter->setEncoderFilterCallbacks(encoder_callbacks_);
  testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);

  Http::UpstreamWatermarkCallbacks& callbacks = filter->upstreamWatermarkCallbacksForTest();
  EXPECT_CALL(decoder_callbacks_, addUpstreamWatermarkCallbacks(testing::Ref(callbacks)));
  filter->initializeInModuleFilter();
  testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);

  const uint64_t high = high_calls_();
  const uint64_t low = low_calls_();
  callbacks.onAboveWriteBufferHighWatermark();
  EXPECT_EQ(high + 1, high_calls_());
  callbacks.onBelowWriteBufferLowWatermark();
  EXPECT_EQ(low + 1, low_calls_());

  EXPECT_CALL(decoder_callbacks_, removeUpstreamWatermarkCallbacks(testing::Ref(callbacks)));
  filter->onDestroy();
}

// The subscription replays an outstanding high watermark from inside the add, which reaches the
// module only after the in-module filter exists, as with the downstream callbacks.
TEST_F(DynamicModuleHttpUpstreamWatermarkTest, SubscriptionReplaysAnOutstandingHighWatermark) {
  auto config = newConfig("http_upstream_watermark", "enable");
  auto filter = std::make_shared<DynamicModuleHttpFilter>(config, stats_store_.symbolTable(), 0);
  filter->initializeInModuleFilter();
  const uint64_t high = high_calls_();
  EXPECT_CALL(decoder_callbacks_, addUpstreamWatermarkCallbacks(_))
      .WillOnce([](Http::UpstreamWatermarkCallbacks& callbacks) {
        callbacks.onAboveWriteBufferHighWatermark();
      });
  filter->setDecoderFilterCallbacks(decoder_callbacks_);
  EXPECT_EQ(high + 1, high_calls_());
  EXPECT_CALL(decoder_callbacks_, removeUpstreamWatermarkCallbacks(_));
  filter->onDestroy();
}

// The downstream add replays an outstanding high watermark into the module, which can end the
// stream from that hook and so destroy the filter inside the add. The filter then subscribes to
// nothing more, rather than reading the decoder callbacks the destroy cleared.
TEST_F(DynamicModuleHttpUpstreamWatermarkTest,
       FilterDestroyedInTheDownstreamReplayDoesNotSubscribe) {
  auto config = newConfig("http_upstream_watermark", "enable");
  auto filter = std::make_shared<DynamicModuleHttpFilter>(config, stats_store_.symbolTable(), 0);
  filter->setEncoderFilterCallbacks(encoder_callbacks_);
  filter->initializeInModuleFilter();
  EXPECT_CALL(decoder_callbacks_, addDownstreamWatermarkCallbacks(testing::Ref(*filter)))
      .WillOnce([&filter](Http::DownstreamWatermarkCallbacks&) { filter->onDestroy(); });
  // The destroy inside the add removes the downstream callbacks the add registered.
  EXPECT_CALL(decoder_callbacks_, removeDownstreamWatermarkCallbacks(testing::Ref(*filter)));
  EXPECT_CALL(decoder_callbacks_, addUpstreamWatermarkCallbacks(_)).Times(0);
  EXPECT_CALL(decoder_callbacks_, removeUpstreamWatermarkCallbacks(_)).Times(0);
  filter->setDecoderFilterCallbacks(decoder_callbacks_);
}

// The upstream add replays an outstanding high watermark into the module, which can end the stream
// from that hook and so destroy the filter inside the add. The destroy then removes the upstream
// callbacks the add registered, so no later low watermark reaches the destroyed filter.
TEST_F(DynamicModuleHttpUpstreamWatermarkTest, FilterDestroyedInTheUpstreamReplayUnsubscribes) {
  auto config = newConfig("http_upstream_watermark", "enable");
  auto filter = std::make_shared<DynamicModuleHttpFilter>(config, stats_store_.symbolTable(), 0);
  filter->setEncoderFilterCallbacks(encoder_callbacks_);
  filter->initializeInModuleFilter();
  Http::UpstreamWatermarkCallbacks& callbacks = filter->upstreamWatermarkCallbacksForTest();
  EXPECT_CALL(decoder_callbacks_, addUpstreamWatermarkCallbacks(testing::Ref(callbacks)))
      .WillOnce([&filter](Http::UpstreamWatermarkCallbacks&) { filter->onDestroy(); });
  EXPECT_CALL(decoder_callbacks_, removeUpstreamWatermarkCallbacks(testing::Ref(callbacks)));
  filter->setDecoderFilterCallbacks(decoder_callbacks_);
  testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);
  // A watermark from a list that still held the entry reaches no module filter.
  const uint64_t high = high_calls_();
  const uint64_t low = low_calls_();
  callbacks.onAboveWriteBufferHighWatermark();
  callbacks.onBelowWriteBufferLowWatermark();
  EXPECT_EQ(high, high_calls_());
  EXPECT_EQ(low, low_calls_());
}

// A second call while the configuration is created changes nothing and still returns true.
TEST_F(DynamicModuleHttpUpstreamWatermarkTest, SecondCallStillEnables) {
  auto config = newConfig("http_upstream_watermark", "enable,enable");
  EXPECT_TRUE(last_enable_result_());
  EXPECT_NE(nullptr, config->on_http_filter_upstream_above_write_buffer_high_watermark_);
}

// A configuration that does not enable the hooks never subscribes, even when its module exports
// them, so its streams are as they were before the hooks existed.
TEST_F(DynamicModuleHttpUpstreamWatermarkTest, ConfigurationThatDoesNotEnableNeverSubscribes) {
  for (const char* module_name : {"http_upstream_watermark", "no_op", "no_op_no_optional_abi"}) {
    SCOPED_TRACE(module_name);
    auto config = newConfig(module_name, "");
    expectNoUpstreamHooks(*config);
    auto filter = std::make_shared<DynamicModuleHttpFilter>(config, stats_store_.symbolTable(), 0);
    EXPECT_CALL(decoder_callbacks_, addUpstreamWatermarkCallbacks(_)).Times(0);
    EXPECT_CALL(decoder_callbacks_, removeUpstreamWatermarkCallbacks(_)).Times(0);
    filter->setDecoderFilterCallbacks(decoder_callbacks_);
    filter->setEncoderFilterCallbacks(encoder_callbacks_);
    filter->initializeInModuleFilter();
    filter->onDestroy();
    testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);
  }
}

// Once the configuration is created, a call enables nothing, so no worker sees its hooks change.
TEST_F(DynamicModuleHttpUpstreamWatermarkTest, CallAfterTheConfigurationIsCreatedEnablesNothing) {
  auto config = newConfig("http_upstream_watermark", "");
  EXPECT_LOG_CONTAINS(
      "error",
      "dynamic module http filter config 'upstream_watermark' can only enable the upstream "
      "watermark hooks while it is created",
      EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_config_enable_upstream_watermark(
          config.get())));
  expectNoUpstreamHooks(*config);
  EXPECT_FALSE(config->upstream_watermark_enabled_);
}

// A module that exports only one of the two hooks cannot enable them, so its configuration
// loads with neither hook set and its filters never subscribe.
TEST_F(DynamicModuleHttpUpstreamWatermarkTest, ModuleWithOneHookEnablesNothing) {
  auto config = newConfig("http_upstream_watermark_high_only", "enable");
  EXPECT_FALSE(last_enable_result_());
  expectNoUpstreamHooks(*config);
  EXPECT_FALSE(config->upstream_watermark_enabled_);
}

// A module that does not export either hook cannot enable them.
TEST_F(DynamicModuleHttpUpstreamWatermarkTest, ModuleWithoutTheHooksEnablesNothing) {
  auto config = newConfig("no_op", "");
  // Reopen the window that envoy_dynamic_module_on_http_filter_config_new holds open.
  config->hook_disabling_frozen_.store(false);
  EXPECT_LOG_CONTAINS(
      "error",
      "dynamic module http filter config 'upstream_watermark' asks for the upstream watermark "
      "hooks, which the module does not both export",
      EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_config_enable_upstream_watermark(
          config.get())));
  EXPECT_FALSE(config->upstream_watermark_enabled_);
}

// A call off the main thread enables nothing, even while the configuration is created. A debug
// build aborts at the Envoy bug in a child process, so the result check runs only in release and
// coverage builds.
TEST_F(DynamicModuleHttpUpstreamWatermarkTest, CallOffTheMainThreadEnablesNothing) {
  auto config = newConfig("http_upstream_watermark", "");
  config->hook_disabling_frozen_.store(false);
  EXPECT_ENVOY_BUG(
      {
        std::thread thread([&] {
          EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_config_enable_upstream_watermark(
              config.get()));
        });
        thread.join();
      },
      "envoy_dynamic_module_callback_http_filter_config_enable_upstream_watermark must be called "
      "on the main thread");
  EXPECT_FALSE(config->upstream_watermark_enabled_);
}

// Tests of envoy_dynamic_module_callback_http_filter_config_set_rejection_message with the Rust
// test module: only the Rust SDK exposes the callback.
class DynamicModuleHttpRejectionMessageTest : public testing::Test {
public:
  absl::StatusOr<DynamicModuleHttpFilterConfigSharedPtr> newConfig(const std::string& filter_name) {
    auto dynamic_module = newDynamicModule(testSharedObjectPath("http", "rust"), false);
    RELEASE_ASSERT(dynamic_module.ok(), std::string(dynamic_module.status().message()));
    return newDynamicModuleHttpFilterConfig(filter_name, "", DefaultMetricsNamespace, false,
                                            std::move(dynamic_module.value()),
                                            *stats_store_.createScope(""), context_);
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  Stats::IsolatedStoreImpl stats_store_;
};

TEST_F(DynamicModuleHttpRejectionMessageTest, MessageIsAppendedToTheError) {
  EXPECT_THAT(newConfig("config_rejection_message"),
              HasStatusMessage("Failed to initialize dynamic module: rejected by the module"));
}

TEST_F(DynamicModuleHttpRejectionMessageTest, ErrorWithoutAMessageIsUnchanged) {
  EXPECT_THAT(newConfig("config_init_failure"),
              HasStatusMessage("Failed to initialize dynamic module"));
}

TEST_F(DynamicModuleHttpRejectionMessageTest, EmptyMessageIsTheSameAsNone) {
  EXPECT_THAT(newConfig("config_empty_rejection_message"),
              HasStatusMessage("Failed to initialize dynamic module"));
}

TEST_F(DynamicModuleHttpRejectionMessageTest, MessageDoesNotRejectAnAcceptedConfiguration) {
  EXPECT_OK(newConfig("config_rejection_message_accepted"));
}

// A call on the main thread while the configuration is created records a copy of the message,
// replacing the one recorded before, and returns true.
TEST_F(DynamicModuleHttpRejectionMessageTest, CallWhileTheConfigurationIsCreatedIsRecorded) {
  auto config = newConfig("config_rejection_message_accepted");
  ASSERT_OK(config);
  // Reopen the window that envoy_dynamic_module_on_http_filter_config_new holds open.
  config.value()->rejection_message_frozen_.store(false);
  std::string message = "recorded";
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_config_set_rejection_message(
      config.value().get(), {message.data(), message.size()}));
  message.assign(message.size(), '!');
  EXPECT_EQ("recorded", config.value()->rejection_message_);
}

// Once the configuration is created, a call records nothing and returns false.
TEST_F(DynamicModuleHttpRejectionMessageTest, CallAfterTheConfigurationIsCreatedRecordsNothing) {
  auto config = newConfig("config_rejection_message_accepted");
  ASSERT_OK(config);
  EXPECT_LOG_CONTAINS(
      "error",
      "dynamic module http filter config 'config_rejection_message_accepted' can only set a "
      "rejection message while it is created",
      EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_config_set_rejection_message(
          config.value().get(), {"late", 4})));
  EXPECT_EQ("not used", config.value()->rejection_message_);
}

// A call off the main thread records nothing, even while the configuration is created, so a thread
// of the module cannot race the factory that reads the message. A debug build aborts at the Envoy
// bug in a child process, so the result check runs, and the message check proves anything, only in
// release and coverage builds.
TEST_F(DynamicModuleHttpRejectionMessageTest, CallOffTheMainThreadRecordsNothing) {
  auto config = newConfig("config_rejection_message_accepted");
  ASSERT_OK(config);
  // Reopen the window that envoy_dynamic_module_on_http_filter_config_new holds open.
  config.value()->rejection_message_frozen_.store(false);
  EXPECT_ENVOY_BUG(
      {
        std::thread thread([&] {
          EXPECT_FALSE(envoy_dynamic_module_callback_http_filter_config_set_rejection_message(
              config.value().get(), {"off thread", 10}));
        });
        thread.join();
      },
      "envoy_dynamic_module_callback_http_filter_config_set_rejection_message must be called on "
      "the main thread");
  EXPECT_EQ("not used", config.value()->rejection_message_);
}

#ifndef __SANITIZE_ADDRESS__
// TODO(wbpcode): address sanitizer cannot handle the cross shared libraries vptr casts.
// and we need to figure out a way to fix it.
auto DynamicModuleHttpLanguageTestsValues = testing::Values("rust", "go", "cpp");
#else
auto DynamicModuleHttpLanguageTestsValues = testing::Values("rust", "go");
#endif

class DynamicModuleHttpLanguageTests : public DynamicModuleTestLanguages {};

INSTANTIATE_TEST_SUITE_P(HttpLanguageTests, DynamicModuleHttpLanguageTests,
                         DynamicModuleHttpLanguageTestsValues,
                         DynamicModuleTestLanguages::languageParamToTestName);

TEST_P(DynamicModuleHttpLanguageTests, ConfigInitializationFailure) {
  auto dynamic_module = newDynamicModule(testSharedObjectPath("http", GetParam()), false);
  EXPECT_OK(dynamic_module);
  Stats::IsolatedStoreImpl stats_store;
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  auto filter_config_or_status = newDynamicModuleHttpFilterConfig(
      "config_init_failure", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
      *stats_store.createScope(""), context);
  EXPECT_THAT(filter_config_or_status,
              HasStatusMessage(HasSubstr("Failed to initialize dynamic module")));
}

// Creating an SDS subscription reaches for the dispatcher's time source, so the simulated time
// system has to be established before the mocks that expect one (``MockStreamInfo``, reached via
// the filter callbacks below).
class DynamicModuleHttpFilterSecretsTest : public Event::TestUsingSimulatedTime,
                                           public testing::Test {};

// This drives the Rust module only; the integration test covers the Go and C++ SDK bindings against
// a real server, so this is not parameterized over the languages like the tests around it.
TEST_F(DynamicModuleHttpFilterSecretsTest, GenericSecretCallbacks) {
  auto dynamic_module = newDynamicModule(testSharedObjectPath("http", "rust"), false);
  ASSERT_TRUE(dynamic_module.ok());

  NiceMock<Server::Configuration::MockServerFactoryContext> context;

  // The module subscribes to this one by name with no config source.
  envoy::extensions::transport_sockets::tls::v3::Secret static_secret;
  TestUtility::loadFromYaml(R"EOF(
name: "static_secret"
generic_secret:
  secret:
    inline_string: "static_value"
)EOF",
                            static_secret);
  ASSERT_TRUE(context.secret_manager_->addStaticSecret(static_secret).ok());

  Stats::IsolatedStoreImpl stats_store;
  auto filter_config_or_status = newDynamicModuleHttpFilterConfig(
      "generic_secret_callbacks", "", DefaultMetricsNamespace, false,
      std::move(dynamic_module.value()), *stats_store.createScope(""), context);
  ASSERT_TRUE(filter_config_or_status.ok());

  // The module also subscribed to a secret over SDS, whose value only arrives once the SDS server
  // delivers it.
  envoy::extensions::transport_sockets::tls::v3::Secret dynamic_secret;
  TestUtility::loadFromYaml(R"EOF(
name: "dynamic_secret"
generic_secret:
  secret:
    inline_string: "dynamic_value"
)EOF",
                            dynamic_secret);
  const auto decoded_resources = TestUtility::decodeResources({dynamic_secret});
  ASSERT_TRUE(context.cluster_manager_.subscription_factory_.callbacks_
                  ->onConfigUpdate(decoded_resources.refvec_, "")
                  .ok());

  // Check the values as Envoy sees them first, so that a mismatch below points at the SDK binding
  // rather than at the subscriptions themselves. The module subscribed the static secret first, so
  // it holds ID 1.
  envoy_dynamic_module_type_envoy_buffer buffer{};
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_config_get_generic_secret(
      filter_config_or_status.value().get(), 1, &buffer));
  EXPECT_EQ(std::string(buffer.ptr, buffer.length), "static_value");
  EXPECT_TRUE(envoy_dynamic_module_callback_http_filter_config_get_generic_secret(
      filter_config_or_status.value().get(), 2, &buffer));
  EXPECT_EQ(std::string(buffer.ptr, buffer.length), "dynamic_value");

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_store.symbolTable(), 0);
  filter->initializeInModuleFilter();
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter->setDecoderFilterCallbacks(decoder_callbacks);
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;
  filter->setEncoderFilterCallbacks(encoder_callbacks);

  // The module copies both secret values onto the request headers. The header ABI reads the map
  // back through the decoder callbacks, so those have to hand out the map under test.
  Http::TestRequestHeaderMapImpl request_headers{};
  EXPECT_CALL(decoder_callbacks, requestHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<Http::RequestHeaderMap>(request_headers)));
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(request_headers, false));
  EXPECT_EQ(request_headers.get_("x-static-secret"), "static_value");
  EXPECT_EQ(request_headers.get_("x-dynamic-secret"), "dynamic_value");
}

TEST_P(DynamicModuleHttpLanguageTests, StatsCallbacks) {
  const std::string filter_name = "stats_callbacks";
  const std::string filter_config = "";
  // TODO: Add non-Rust test program once we have non-Rust SDK.
  auto dynamic_module = newDynamicModule(testSharedObjectPath("http", GetParam()), false);
  if (!dynamic_module.ok()) {
    ENVOY_LOG_MISC(debug, "Failed to load dynamic module: {}", dynamic_module.status().message());
  }
  EXPECT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::TestUtil::TestStore stats_store;
  Stats::TestUtil::TestScope stats_scope{"", stats_store};
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope.symbolTable(), 0);
  filter->initializeInModuleFilter();

  Stats::CounterOptConstRef counter =
      stats_store.findCounterByString("dynamicmodulescustom.streams_total");
  EXPECT_TRUE(counter.has_value());
  EXPECT_EQ(counter->value(), 1);
  Stats::GaugeOptConstRef gauge =
      stats_store.findGaugeByString("dynamicmodulescustom.concurrent_streams");
  EXPECT_TRUE(gauge.has_value());
  EXPECT_EQ(gauge->value(), 1);
  Stats::GaugeOptConstRef magicNumberGauge =
      stats_store.findGaugeByString("dynamicmodulescustom.magic_number");
  EXPECT_TRUE(gauge.has_value());
  EXPECT_EQ(magicNumberGauge->value(), 42);
  Stats::HistogramOptConstRef histogram =
      stats_store.findHistogramByString("dynamicmodulescustom.ones");
  EXPECT_TRUE(histogram.has_value());
  EXPECT_FALSE(stats_store.histogramRecordedValues("dynamicmodulescustom.ones"));

  Stats::CounterOptConstRef counter_vec_increment =
      stats_store.findCounterByString("dynamicmodulescustom.test_counter_vec.test_label.increment");
  EXPECT_TRUE(counter_vec_increment.has_value());
  EXPECT_EQ(counter_vec_increment->value(), 1);
  Stats::GaugeOptConstRef gauge_vec_increase =
      stats_store.findGaugeByString("dynamicmodulescustom.test_gauge_vec.test_label.increase");
  EXPECT_TRUE(gauge_vec_increase.has_value());
  EXPECT_EQ(gauge_vec_increase->value(), 1);
  Stats::GaugeOptConstRef gauge_vec_decrease =
      stats_store.findGaugeByString("dynamicmodulescustom.test_gauge_vec.test_label.decrease");
  EXPECT_TRUE(gauge_vec_decrease.has_value());
  EXPECT_EQ(gauge_vec_decrease->value(), 2);
  Stats::GaugeOptConstRef gauge_vec_set =
      stats_store.findGaugeByString("dynamicmodulescustom.test_gauge_vec.test_label.set");
  EXPECT_TRUE(gauge_vec_set.has_value());
  EXPECT_EQ(gauge_vec_set->value(), 9001);
  Stats::HistogramOptConstRef histogram_vec_record = stats_store.findHistogramByString(
      "dynamicmodulescustom.test_histogram_vec.test_label.record");
  EXPECT_TRUE(histogram_vec_record.has_value());
  EXPECT_EQ(stats_store.histogramValues("dynamicmodulescustom.test_histogram_vec.test_label.record",
                                        false),
            (std::vector<uint64_t>{1}));

  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(decoder_callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  Http::MockDownstreamStreamFilterCallbacks downstream_callbacks;
  filter->setDecoderFilterCallbacks(decoder_callbacks);
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;
  filter->setEncoderFilterCallbacks(encoder_callbacks);

  std::initializer_list<std::pair<std::string, std::string>> headers = {{"header", "header_value"}};
  Http::TestRequestHeaderMapImpl request_headers{headers};
  Http::TestRequestTrailerMapImpl request_trailers{headers};
  Http::TestResponseHeaderMapImpl response_headers{headers};
  Http::TestResponseTrailerMapImpl response_trailers{headers};
  EXPECT_CALL(decoder_callbacks, requestHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<RequestHeaderMap>(request_headers)));

  EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(request_headers, false));
  Stats::CounterOptConstRef counter_vec_header = stats_store.findCounterByString(
      "dynamicmodulescustom.test_counter_vec.test_label.header_value");
  EXPECT_EQ(counter_vec_header->value(), 1);
  Stats::GaugeOptConstRef gauge_vec_header =
      stats_store.findGaugeByString("dynamicmodulescustom.test_gauge_vec.test_label.header_value");
  EXPECT_EQ(gauge_vec_header->value(), 1);
  Stats::HistogramOptConstRef histogram_vec_header = stats_store.findHistogramByString(
      "dynamicmodulescustom.test_histogram_vec.test_label.header_value");
  EXPECT_TRUE(histogram_vec_header.has_value());
  EXPECT_EQ(stats_store.histogramValues(
                "dynamicmodulescustom.test_histogram_vec.test_label.header_value", false),
            (std::vector<uint64_t>{1}));

  EXPECT_EQ(FilterTrailersStatus::Continue, filter->decodeTrailers(request_trailers));
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->encodeHeaders(response_headers, false));
  EXPECT_EQ(FilterTrailersStatus::Continue, filter->encodeTrailers(response_trailers));
  EXPECT_EQ(counter->value(), 1);
  EXPECT_EQ(gauge->value(), 1);
  EXPECT_EQ(stats_store.histogramValues("dynamicmodulescustom.ones", false),
            (std::vector<uint64_t>{1}));

  filter->onStreamComplete();
  EXPECT_EQ(counter->value(), 1);
  EXPECT_EQ(gauge->value(), 0);
  EXPECT_EQ(stats_store.histogramValues("dynamicmodulescustom.ones", false),
            (std::vector<uint64_t>{1}));
  Stats::CounterOptConstRef counter_vec_local_var =
      stats_store.findCounterByString("dynamicmodulescustom.test_counter_vec.test_label.local_var");
  EXPECT_EQ(counter_vec_local_var->value(), 1);
  Stats::GaugeOptConstRef gauge_vec_local_var =
      stats_store.findGaugeByString("dynamicmodulescustom.test_gauge_vec.test_label.local_var");
  EXPECT_EQ(gauge_vec_local_var->value(), 1);
  Stats::HistogramOptConstRef histogram_vec_local_var = stats_store.findHistogramByString(
      "dynamicmodulescustom.test_histogram_vec.test_label.local_var");
  EXPECT_TRUE(histogram_vec_local_var.has_value());
  EXPECT_EQ(stats_store.histogramValues(
                "dynamicmodulescustom.test_histogram_vec.test_label.local_var", false),
            (std::vector<uint64_t>{1}));
  filter->onDestroy();
}

TEST_P(DynamicModuleHttpLanguageTests, HeaderCallbacks) {
  const std::string filter_name = "header_callbacks";
  const std::string filter_config = "";
  // TODO: Add non-Rust test program once we have non-Rust SDK.
  auto dynamic_module = newDynamicModule(testSharedObjectPath("http", GetParam()), false);
  if (!dynamic_module.ok()) {
    ENVOY_LOG_MISC(debug, "Failed to load dynamic module: {}", dynamic_module.status().message());
  }
  EXPECT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_store.createScope(""), context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_store.symbolTable(), 0);
  filter->initializeInModuleFilter();

  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(decoder_callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  Http::MockDownstreamStreamFilterCallbacks downstream_callbacks;
  EXPECT_CALL(downstream_callbacks, clearRouteCache());
  EXPECT_CALL(downstream_callbacks, refreshRouteCluster());
  EXPECT_CALL(stream_info, setShouldDrainConnectionUponCompletion(true));
  EXPECT_CALL(decoder_callbacks, downstreamCallbacks())
      .WillRepeatedly(
          testing::Return(OptRef<DownstreamStreamFilterCallbacks>(downstream_callbacks)));
  filter->setDecoderFilterCallbacks(decoder_callbacks);

  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;
  filter->setEncoderFilterCallbacks(encoder_callbacks);

  NiceMock<StreamInfo::MockStreamInfo> info;
  EXPECT_CALL(stream_info, downstreamAddressProvider())
      .WillRepeatedly(testing::ReturnPointee(info.downstream_connection_info_provider_));
  auto addr = Envoy::Network::Utility::parseInternetAddressNoThrow("1.1.1.1", 1234, false);
  info.downstream_connection_info_provider_->setRemoteAddress(addr);
  info.downstream_connection_info_provider_->setRequestedServerName("example.com");

  std::initializer_list<std::pair<std::string, std::string>> headers = {
      {"single", "value"}, {"multi", "value1"}, {"multi", "value2"}, {"to-be-deleted", "value"}};
  Http::TestRequestHeaderMapImpl request_headers{headers};
  Http::TestRequestTrailerMapImpl request_trailers{headers};
  Http::TestResponseHeaderMapImpl response_headers{headers};
  Http::TestResponseTrailerMapImpl response_trailers{headers};
  EXPECT_CALL(decoder_callbacks, requestHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<RequestHeaderMap>(request_headers)));
  EXPECT_CALL(decoder_callbacks, requestTrailers())
      .WillRepeatedly(testing::Return(makeOptRef<RequestTrailerMap>(request_trailers)));
  EXPECT_CALL(encoder_callbacks, responseHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<ResponseHeaderMap>(response_headers)));
  EXPECT_CALL(encoder_callbacks, responseTrailers())
      .WillRepeatedly(testing::Return(makeOptRef<ResponseTrailerMap>(response_trailers)));
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(request_headers, false));
  EXPECT_EQ(FilterTrailersStatus::Continue, filter->decodeTrailers(request_trailers));
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->encodeHeaders(response_headers, false));
  EXPECT_EQ(FilterTrailersStatus::Continue, filter->encodeTrailers(response_trailers));

  filter->onDestroy();
}

// Exercise the Rust SDK wrappers against real Envoy ABI callbacks.
class DynamicModuleHttpNestedMetadataTest : public Event::TestUsingSimulatedTime,
                                            public testing::Test {};

TEST_F(DynamicModuleHttpNestedMetadataTest, Rust) {
  auto dynamic_module = newDynamicModule(testSharedObjectPath("http", "rust"), false);
  ASSERT_OK(dynamic_module);
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");
  auto config = newDynamicModuleHttpFilterConfig(
      "nested_metadata_callbacks", "", DefaultMetricsNamespace, false,
      std::move(dynamic_module.value()), *stats_scope, context);
  ASSERT_OK(config);
  auto filter =
      std::make_shared<DynamicModuleHttpFilter>(config.value(), stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  TestUtility::loadFromJson(R"EOF({
    "claims": {
      "sub": "user-123", "exp": 123, "active": false, "verified": true, "": "empty-key",
      "a": {"b": {"c": {"d": {"e": {"f": {"g": {"role.name": "admin"}}}}}}},
      "values": ["admin", 42, false, {"items": [["nested"]]}]
    }
  })EOF",
                            (*callbacks.stream_info_.metadata_
                                  .mutable_filter_metadata())["envoy.filters.http.jwt_authn"]);
  auto route = std::make_shared<NiceMock<Router::MockRoute>>();
  TestUtility::loadFromJson(
      R"EOF({"claims":{"sub":"route-subject"}})EOF",
      (*route->metadata_.mutable_filter_metadata())["envoy.filters.http.jwt_authn"]);
  callbacks.stream_info_.route_ = route;
  filter->setDecoderFilterCallbacks(callbacks);
  Http::TestRequestHeaderMapImpl headers{};
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(headers, true));
  filter->onDestroy();
}

TEST_P(DynamicModuleHttpLanguageTests, DynamicMetadataCallbacks) {
  const std::string filter_name = "dynamic_metadata_callbacks";
  const std::string filter_config = "";
  // TODO: Add non-Rust test program once we have non-Rust SDK.
  auto dynamic_module = newDynamicModule(testSharedObjectPath("http", GetParam()), false);
  if (!dynamic_module.ok()) {
    ENVOY_LOG_MISC(debug, "Failed to load dynamic module: {}", dynamic_module.status().message());
  }
  EXPECT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();

  auto route = std::make_shared<NiceMock<Router::MockRoute>>();
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(stream_info, dynamicMetadata()).WillRepeatedly(testing::ReturnRef(metadata));

  stream_info.route_ = route;
  EXPECT_CALL(callbacks, clusterInfo()).Times(testing::AnyNumber());

  Envoy::Config::Metadata::mutableMetadataValue(callbacks.cluster_info_->metadata_, "metadata",
                                                "cluster_key")
      .set_string_value("cluster");
  Envoy::Config::Metadata::mutableMetadataValue(route->metadata_, "metadata", "route_key")
      .set_string_value("route");

  auto upstream_info = std::make_shared<NiceMock<StreamInfo::MockUpstreamInfo>>();
  auto upstream_host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  auto host_metadata = std::make_shared<envoy::config::core::v3::Metadata>();
  EXPECT_CALL(*upstream_host, metadata()).WillRepeatedly(testing::Return(host_metadata));
  EXPECT_CALL(stream_info, upstreamInfo()).WillRepeatedly(testing::Return(upstream_info));

  upstream_info->upstream_host_ = upstream_host;
  Envoy::Config::Metadata::mutableMetadataValue(*host_metadata, "metadata", "host_key")
      .set_string_value("host");
  filter->setDecoderFilterCallbacks(callbacks);

  Http::TestRequestHeaderMapImpl request_headers{};
  Http::TestResponseHeaderMapImpl response_headers{};
  Buffer::OwnedImpl data;
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(request_headers, false));
  EXPECT_EQ(FilterDataStatus::Continue, filter->decodeData(data, false));
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->encodeHeaders(response_headers, false));
  EXPECT_EQ(FilterDataStatus::Continue, filter->encodeData(data, false));

  // Check dynamic metadata set by the filter during even hooks.
  auto ns_req_header = metadata.filter_metadata().find("ns_req_header");
  ASSERT_NE(ns_req_header, metadata.filter_metadata().end());
  auto key = ns_req_header->second.fields().find("key");
  ASSERT_NE(key, ns_req_header->second.fields().end());
  EXPECT_EQ(key->second.number_value(), 123);
  auto ns_res_header = metadata.filter_metadata().find("ns_res_header");
  ASSERT_NE(ns_res_header, metadata.filter_metadata().end());
  key = ns_res_header->second.fields().find("key");
  ASSERT_NE(key, ns_res_header->second.fields().end());
  EXPECT_EQ(key->second.number_value(), 123);
  // The batch and raw-bytes SDK wrappers are Rust-only, so scope these assertions to the rust
  // parameterization like the other language guards in the dynamic_modules integration tests.
  if (GetParam() == "rust") {
    auto ns_req_header_batch = metadata.filter_metadata().find("ns_req_header_batch");
    ASSERT_NE(ns_req_header_batch, metadata.filter_metadata().end());
    auto batch_k1 = ns_req_header_batch->second.fields().find("k1");
    ASSERT_NE(batch_k1, ns_req_header_batch->second.fields().end());
    EXPECT_EQ(batch_k1->second.string_value(), "v1");
    auto batch_k2 = ns_req_header_batch->second.fields().find("k2");
    ASSERT_NE(batch_k2, ns_req_header_batch->second.fields().end());
    EXPECT_EQ(batch_k2->second.string_value(), "v2");
    // The empty batch must not have created a namespace.
    EXPECT_EQ(metadata.filter_metadata().find("ns_req_header_batch_empty"),
              metadata.filter_metadata().end());
    // The non-UTF-8 byte value round-trips through the string value unchanged.
    auto ns_req_header_bytes = metadata.filter_metadata().find("ns_req_header_bytes");
    ASSERT_NE(ns_req_header_bytes, metadata.filter_metadata().end());
    auto bytes_key = ns_req_header_bytes->second.fields().find("key");
    ASSERT_NE(bytes_key, ns_req_header_bytes->second.fields().end());
    EXPECT_EQ(bytes_key->second.string_value(), std::string("\xff\x00\xfe", 3));
  }
  // A whole namespace set from a serialized google.protobuf.Struct via the struct setter.
  auto ns_req_header_struct = metadata.filter_metadata().find("ns_req_header_struct");
  ASSERT_NE(ns_req_header_struct, metadata.filter_metadata().end());
  auto struct_k = ns_req_header_struct->second.fields().find("k");
  ASSERT_NE(struct_k, ns_req_header_struct->second.fields().end());
  EXPECT_EQ(struct_k->second.string_value(), "v");
  // A whole typed namespace set from a serialized google.protobuf.Any via the typed setter.
  auto ns_req_header_typed = metadata.typed_filter_metadata().find("ns_req_header_typed");
  ASSERT_NE(ns_req_header_typed, metadata.typed_filter_metadata().end());
  EXPECT_EQ(ns_req_header_typed->second.type_url(), "t/x");
  EXPECT_EQ(ns_req_header_typed->second.value(), std::string("\x01\x02", 2));
  auto ns_req_body = metadata.filter_metadata().find("ns_req_body");
  ASSERT_NE(ns_req_body, metadata.filter_metadata().end());
  key = ns_req_body->second.fields().find("key");
  ASSERT_NE(key, ns_req_body->second.fields().end());
  EXPECT_EQ(key->second.string_value(), "value");
  // The module stored an empty string here; its own read-back fails decodeData when absent.
  key = ns_req_body->second.fields().find("empty_key");
  ASSERT_NE(key, ns_req_body->second.fields().end());
  EXPECT_TRUE(key->second.has_string_value());
  EXPECT_EQ(key->second.string_value(), "");
  auto ns_res_body = metadata.filter_metadata().find("ns_res_body");
  ASSERT_NE(ns_res_body, metadata.filter_metadata().end());
  key = ns_res_body->second.fields().find("key");
  ASSERT_NE(key, ns_res_body->second.fields().end());
  EXPECT_EQ(key->second.string_value(), "value");

  // Check list metadata set by the filter during on_response_body.
  auto ns_list = metadata.filter_metadata().find("ns_list");
  // Verify number list.
  auto list_key = ns_list->second.fields().find("list_key");
  EXPECT_THAT(list_key->second,
              IsStructValueList(ElementsAre(IsStructValueNumber(1.0), IsStructValueNumber(2.0),
                                            IsStructValueNumber(3.0))));
  // Verify string list.
  auto str_list_key = ns_list->second.fields().find("str_list_key");
  EXPECT_THAT(str_list_key->second, IsStructValueList(ElementsAre(IsStructValueString("hello"),
                                                                  IsStructValueString("world"))));
  // Verify bool list.
  auto bool_list_key = ns_list->second.fields().find("bool_list_key");
  EXPECT_THAT(bool_list_key->second,
              IsStructValueList(ElementsAre(IsStructValueBool(true), IsStructValueBool(false))));

  filter->onDestroy();
}

TEST_P(DynamicModuleHttpLanguageTests, FilterStateCallbacks) {
  const std::string filter_name = "filter_state_callbacks";
  const std::string filter_config = "";
  // TODO: Add non-Rust test program once we have non-Rust SDK.
  auto dynamic_module = newDynamicModule(testSharedObjectPath("http", GetParam()), false);
  if (!dynamic_module.ok()) {
    ENVOY_LOG_MISC(debug, "Failed to load dynamic module: {}", dynamic_module.status().message());
  }
  EXPECT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter->setDecoderFilterCallbacks(callbacks);

  Http::TestRequestHeaderMapImpl request_headers{};
  Http::TestRequestTrailerMapImpl request_trailers{};
  Http::TestResponseHeaderMapImpl response_headers{};
  Http::TestResponseTrailerMapImpl response_trailers{};
  Buffer::OwnedImpl data;
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(request_headers, false));
  EXPECT_EQ(FilterDataStatus::Continue, filter->decodeData(data, false));
  EXPECT_EQ(FilterTrailersStatus::Continue, filter->decodeTrailers(request_trailers));
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->encodeHeaders(response_headers, false));
  EXPECT_EQ(FilterDataStatus::Continue, filter->encodeData(data, false));
  EXPECT_EQ(FilterTrailersStatus::Continue, filter->encodeTrailers(response_trailers));

  // Check filter state set by the filter during even hooks.
  const auto* req_header_value =
      stream_info.filterState()->getDataReadOnly<Router::StringAccessor>("req_header_key");
  ASSERT_NE(req_header_value, nullptr);
  EXPECT_EQ(req_header_value->serializeAsString(), "req_header_value");
  const auto* req_body_value =
      stream_info.filterState()->getDataReadOnly<Router::StringAccessor>("req_body_key");
  ASSERT_NE(req_body_value, nullptr);
  EXPECT_EQ(req_body_value->serializeAsString(), "req_body_value");
  // The module stored an empty value here; its own read-back fails decodeData when absent.
  const auto* req_body_empty_value =
      stream_info.filterState()->getDataReadOnly<Router::StringAccessor>("req_body_empty_key");
  ASSERT_NE(req_body_empty_value, nullptr);
  EXPECT_EQ(req_body_empty_value->serializeAsString(), "");
  const auto* req_trailer_value =
      stream_info.filterState()->getDataReadOnly<Router::StringAccessor>("req_trailer_key");
  ASSERT_NE(req_trailer_value, nullptr);
  EXPECT_EQ(req_trailer_value->serializeAsString(), "req_trailer_value");
  const auto* res_header_value =
      stream_info.filterState()->getDataReadOnly<Router::StringAccessor>("res_header_key");
  ASSERT_NE(res_header_value, nullptr);
  EXPECT_EQ(res_header_value->serializeAsString(), "res_header_value");
  const auto* res_body_value =
      stream_info.filterState()->getDataReadOnly<Router::StringAccessor>("res_body_key");
  ASSERT_NE(res_body_value, nullptr);
  EXPECT_EQ(res_body_value->serializeAsString(), "res_body_value");
  const auto* res_trailer_value =
      stream_info.filterState()->getDataReadOnly<Router::StringAccessor>("res_trailer_key");
  ASSERT_NE(res_trailer_value, nullptr);
  EXPECT_EQ(res_trailer_value->serializeAsString(), "res_trailer_value");
  // There is no filter state named key set by the filter.
  const auto* value = stream_info.filterState()->getDataReadOnly<Router::StringAccessor>("key");
  ASSERT_EQ(value, nullptr);
  const auto* typed_value = stream_info.filterState()->getDataReadOnly<Router::StringAccessor>(
      "envoy.test.http_typed_object_for_sdk");
  ASSERT_NE(typed_value, nullptr);
  EXPECT_EQ(typed_value->serializeAsString(), "typed_value");
  const auto* shared_value =
      stream_info.filterState()->getDataReadOnly<Router::StringAccessor>("shared_filter_state_key");
  ASSERT_NE(shared_value, nullptr);
  EXPECT_EQ(shared_value->serializeAsString(), "shared_filter_state_value");
  EXPECT_TRUE(stream_info.filterState()->hasDataAtOrAboveLifeSpan(
      StreamInfo::FilterState::LifeSpan::Connection));
  const auto shared_objects = stream_info.filterState()->objectsSharedWithUpstreamConnection();
  ASSERT_NE(shared_objects, nullptr);
  ASSERT_EQ(shared_objects->size(), 1);
  EXPECT_EQ(shared_objects->at(0).name_, "shared_filter_state_key");
  EXPECT_EQ(shared_objects->at(0).stream_sharing_,
            StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection);

  filter->onStreamComplete();
  const auto* stream_complete_value =
      stream_info.filterState()->getDataReadOnly<Router::StringAccessor>("stream_complete_key");
  ASSERT_NE(stream_complete_value, nullptr);
  EXPECT_EQ(stream_complete_value->serializeAsString(), "stream_complete_value");
}

TEST_P(DynamicModuleHttpLanguageTests, LocalReplyCallbacks) {
  const std::string filter_name = "local_reply_callbacks";
  const std::string filter_config = "";

  auto dynamic_module = newDynamicModule(testSharedObjectPath("http", GetParam()), false);
  EXPECT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_store.createScope(""), context);
  ASSERT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_store.symbolTable(), 0);
  filter->initializeInModuleFilter();

  const Http::StreamFilterBase::LocalReplyData local_reply_data{Http::Code::Unauthorized,
                                                                std::nullopt, "local-reply", false};
  EXPECT_EQ(Http::LocalErrorStatus::ContinueAndResetStream, filter->onLocalReply(local_reply_data));

  filter->onDestroy();
}

// A module that sends a response, resets the stream or continues the chain from the local reply
// hook or the stream complete hook acts where the filter manager forbids it. The hook runs with a
// local reply already in progress, or after the stream completed, so the calls are dropped.
class DynamicModuleHttpStreamControlGuardTest : public testing::Test {
public:
  void SetUp() override {
    auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
    ASSERT_OK(dynamic_module);
    auto filter_config_or_status = newDynamicModuleHttpFilterConfig(
        "stream_control_guard", "", DefaultMetricsNamespace, false,
        std::move(dynamic_module.value()), *stats_store_.createScope(""), context_);
    ASSERT_OK(filter_config_or_status);
    config_ = filter_config_or_status.value();
    filter_ = std::make_shared<DynamicModuleHttpFilter>(config_, stats_store_.symbolTable(), 0);
    filter_->initializeInModuleFilter();
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
    g_recreate_stream_result = true;
    g_append_body_result = true;
    stopBothDirections();
  }

  void TearDown() override {
    filter_->onDestroy();
    resetTestHookStatuses();
  }

  // Stops both directions on their headers, so a continue the guard lets through reaches the mocks.
  void stopBothDirections() {
    config_->on_http_filter_request_headers_ = testRequestHeaders;
    config_->on_http_filter_response_headers_ = testResponseHeaders;
    test_request_headers_status =
        envoy_dynamic_module_type_on_http_filter_request_headers_status_StopIteration;
    test_response_headers_status =
        envoy_dynamic_module_type_on_http_filter_response_headers_status_StopIteration;
    EXPECT_EQ(FilterHeadersStatus::StopIteration, filter_->decodeHeaders(request_headers_, false));
    EXPECT_EQ(FilterHeadersStatus::StopIteration, filter_->encodeHeaders(response_headers_, false));
  }

  // `graceful_go_aways` is the number of graceful go away calls that reach the mock, which the
  // guard leaves alone.
  void expectEveryStreamControlDropped(int graceful_go_aways = 1) {
    EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
    EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, _)).Times(0);
    EXPECT_CALL(decoder_callbacks_, encodeData(_, _)).Times(0);
    EXPECT_CALL(decoder_callbacks_, encodeTrailers_(_)).Times(0);
    EXPECT_CALL(decoder_callbacks_, resetStream(_, _)).Times(0);
    // An immediate go away resets every stream, this one included. A graceful one only drains.
    EXPECT_CALL(decoder_callbacks_, sendGoAwayAndClose(false)).Times(0);
    EXPECT_CALL(decoder_callbacks_, sendGoAwayAndClose(true)).Times(graceful_go_aways);
    EXPECT_CALL(decoder_callbacks_, addDecodedData(_, _)).Times(0);
    EXPECT_CALL(encoder_callbacks_, addEncodedData(_, _)).Times(0);
    EXPECT_CALL(decoder_callbacks_, recreateStream(_)).Times(0);
    EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
    EXPECT_CALL(encoder_callbacks_, continueEncoding()).Times(0);
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  Stats::IsolatedStoreImpl stats_store_;
  DynamicModuleHttpFilterConfigSharedPtr config_;
  std::shared_ptr<DynamicModuleHttpFilter> filter_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  TestRequestHeaderMapImpl request_headers_{{":path", "/"}};
  TestResponseHeaderMapImpl response_headers_{{":status", "200"}};
};

TEST_F(DynamicModuleHttpStreamControlGuardTest, LocalReplyHookDropsStreamControl) {
  config_->on_http_filter_local_reply_ = testLocalReplyCallsStreamControl;
  expectEveryStreamControlDropped();

  const Http::StreamFilterBase::LocalReplyData local_reply_data{Http::Code::Unauthorized,
                                                                std::nullopt, "local-reply", false};
  EXPECT_EQ(Http::LocalErrorStatus::Continue, filter_->onLocalReply(local_reply_data));
  EXPECT_FALSE(g_recreate_stream_result);
  EXPECT_FALSE(g_append_body_result);
}

// The guard covers only the hook, so the same calls work once it has returned.
TEST_F(DynamicModuleHttpStreamControlGuardTest, StreamControlWorksAfterLocalReplyHook) {
  config_->on_http_filter_local_reply_ = testLocalReplyCallsStreamControl;
  {
    expectEveryStreamControlDropped();
    const Http::StreamFilterBase::LocalReplyData local_reply_data{
        Http::Code::Unauthorized, std::nullopt, "local-reply", false};
    filter_->onLocalReply(local_reply_data);
    testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);
    testing::Mock::VerifyAndClearExpectations(&encoder_callbacks_);
  }

  EXPECT_CALL(decoder_callbacks_, resetStream(Http::StreamResetReason::LocalReset, _));
  EXPECT_CALL(decoder_callbacks_, sendGoAwayAndClose(false));
  EXPECT_CALL(decoder_callbacks_, sendGoAwayAndClose(true));
  EXPECT_CALL(decoder_callbacks_, recreateStream(testing::IsNull()))
      .WillOnce(testing::Return(true));
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  EXPECT_CALL(encoder_callbacks_, continueEncoding());
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::ServiceUnavailable, _, _, _, _))
      .WillOnce(testing::Return());
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, false));
  EXPECT_CALL(decoder_callbacks_, encodeData(_, false));
  EXPECT_CALL(decoder_callbacks_, encodeTrailers_(_));
  EXPECT_CALL(decoder_callbacks_, addDecodedData(_, true));
  EXPECT_CALL(encoder_callbacks_, addEncodedData(_, true));
  callEveryStreamControlCallback(static_cast<void*>(filter_.get()));
  EXPECT_TRUE(g_recreate_stream_result);
  EXPECT_TRUE(g_append_body_result);
}

// Appending to data that is already buffered can cross the buffer limit, which makes the filter
// manager send a local reply, so the append is dropped in the local reply hook too.
TEST_F(DynamicModuleHttpStreamControlGuardTest, AppendToBufferedBodyDroppedInLocalReplyHook) {
  Buffer::OwnedImpl request_buffer("request");
  Buffer::OwnedImpl response_buffer("response");
  ON_CALL(decoder_callbacks_, decodingBuffer()).WillByDefault(testing::Return(&request_buffer));
  ON_CALL(encoder_callbacks_, encodingBuffer()).WillByDefault(testing::Return(&response_buffer));
  config_->on_http_filter_local_reply_ = testLocalReplyCallsStreamControl;
  {
    expectEveryStreamControlDropped();
    EXPECT_CALL(decoder_callbacks_, modifyDecodingBuffer(_)).Times(0);
    EXPECT_CALL(encoder_callbacks_, modifyEncodingBuffer(_)).Times(0);
    const Http::StreamFilterBase::LocalReplyData local_reply_data{
        Http::Code::Unauthorized, std::nullopt, "local-reply", false};
    filter_->onLocalReply(local_reply_data);
    EXPECT_FALSE(g_append_body_result);
    testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);
    testing::Mock::VerifyAndClearExpectations(&encoder_callbacks_);
  }

  // Once the hook has returned the same appends reach the buffers.
  EXPECT_CALL(decoder_callbacks_, modifyDecodingBuffer(_));
  EXPECT_CALL(encoder_callbacks_, modifyEncodingBuffer(_));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      static_cast<void*>(filter_.get()),
      envoy_dynamic_module_type_http_body_type_BufferedRequestBody, {"x", 1}));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_append_body(
      static_cast<void*>(filter_.get()),
      envoy_dynamic_module_type_http_body_type_BufferedResponseBody, {"x", 1}));
}

TEST_F(DynamicModuleHttpStreamControlGuardTest, StreamCompleteHookDropsStreamControl) {
  config_->on_http_filter_stream_complete_ = testStreamCompleteCallsStreamControl;
  // Two rounds of calls reach the mock, the hook and the one after it.
  expectEveryStreamControlDropped(2);

  filter_->onStreamComplete();
  EXPECT_FALSE(g_recreate_stream_result);
  EXPECT_FALSE(g_append_body_result);

  // The stream stays complete, so a call after the hook is dropped too.
  g_recreate_stream_result = true;
  g_append_body_result = true;
  callEveryStreamControlCallback(static_cast<void*>(filter_.get()));
  EXPECT_FALSE(g_recreate_stream_result);
  EXPECT_FALSE(g_append_body_result);
}

TEST_P(DynamicModuleHttpLanguageTests, ResetStream) {
  const std::string filter_name = "reset_stream";
  const std::string filter_config = "";

  auto dynamic_module = newDynamicModule(testSharedObjectPath("http", GetParam()), false);
  EXPECT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_store.createScope(""), context);
  ASSERT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_store.symbolTable(), 0);
  filter->initializeInModuleFilter();

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  filter->setDecoderFilterCallbacks(callbacks);
  EXPECT_CALL(callbacks, resetStream(Http::StreamResetReason::LocalReset, "details"));

  Http::TestRequestHeaderMapImpl request_headers{{}};
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(request_headers, false));

  filter->onDestroy();
}

TEST_P(DynamicModuleHttpLanguageTests, TasksThatNeverRunAreReleased) {
  if (GetParam() == "rust") {
    GTEST_SKIP() << "the Rust SDK schedules event ids, which hold nothing";
  }
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ON_CALL(context.dispatcher_, post(_)).WillByDefault([](Event::PostCb) {});
  Stats::IsolatedStoreImpl stats_store;

  PendingTaskModule(testSharedObjectPath("http", GetParam()))
      .expectFiltersReleased(
          GetParam(),
          [&](DynamicModulePtr module, const std::string& mode) {
            return newDynamicModuleHttpFilterConfig("pending_task", mode, DefaultMetricsNamespace,
                                                    false, std::move(module),
                                                    *stats_store.createScope(""), context);
          },
          [&](const DynamicModuleHttpFilterConfigSharedPtr& config, const std::string& mode) {
            NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
            ON_CALL(callbacks.dispatcher_, post(_)).WillByDefault([](Event::PostCb) {});
            auto filter =
                std::make_shared<DynamicModuleHttpFilter>(config, stats_store.symbolTable(), 0);
            filter->setDecoderFilterCallbacks(callbacks);
            filter->initializeInModuleFilter();
            Http::TestRequestHeaderMapImpl request_headers{};
            EXPECT_EQ(FilterHeadersStatus::StopIteration,
                      filter->decodeHeaders(request_headers, true));
            // An upstream filter is destroyed without this call, as in the other modes.
            if (mode == "before_destroy") {
              filter->onStreamComplete();
            }
            const std::weak_ptr<void> target = filter->ensureSchedulerTarget();
            filter->onDestroy();
            filter.reset();
            callbacks.dispatcher_.to_delete_.clear();
            return target;
          });
}

TEST_P(DynamicModuleHttpLanguageTests, SendGoAwayAndClose) {
  const std::string filter_name = "send_go_away_and_close";
  const std::string filter_config = "";

  auto dynamic_module = newDynamicModule(testSharedObjectPath("http", GetParam()), false);
  EXPECT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_store.createScope(""), context);
  ASSERT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_store.symbolTable(), 0);
  filter->initializeInModuleFilter();

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  filter->setDecoderFilterCallbacks(callbacks);
  EXPECT_CALL(callbacks, sendGoAwayAndClose(true));

  Http::TestRequestHeaderMapImpl request_headers{{}};
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(request_headers, false));

  filter->onDestroy();
}

TEST_P(DynamicModuleHttpLanguageTests, RecreateStream) {
  const std::string filter_name = "recreate_stream";
  const std::string filter_config = "";

  auto dynamic_module = newDynamicModule(testSharedObjectPath("http", GetParam()), false);
  EXPECT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_store.createScope(""), context);
  ASSERT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_store.symbolTable(), 0);
  filter->initializeInModuleFilter();

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  filter->setDecoderFilterCallbacks(callbacks);
  EXPECT_CALL(callbacks, recreateStream(NotNull()))
      .WillOnce([](const Http::ResponseHeaderMap* headers) {
        EXPECT_EQ(headers->getStatusValue(), "302");
        const auto location = headers->get(Http::LowerCaseString("location"));
        EXPECT_FALSE(location.empty());
        EXPECT_EQ(location[0]->value().getStringView(), "/recreated");
        return true;
      });

  Http::TestRequestHeaderMapImpl request_headers{{}};
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(request_headers, false));

  filter->onDestroy();
}

// Go filter state objects are destroyed exactly once, and a panic in a destroy hook is recovered.
TEST_P(DynamicModuleHttpLanguageTests, FilterStateObjectCallbacks) {
  if (GetParam() != "go") {
    GTEST_SKIP() << "the filter_state_object_callbacks filter is only in the go test module";
  }
  auto dynamic_module = newDynamicModule(testSharedObjectPath("http", GetParam()), false);
  EXPECT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");
  auto filter_config_or_status = newDynamicModuleHttpFilterConfig(
      "filter_state_object_callbacks", "", DefaultMetricsNamespace, false,
      std::move(dynamic_module.value()), *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  EXPECT_LOG_CONTAINS("info", "filter state object rejected destroyed",
                      { filter->initializeInModuleFilter(); });

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));
  EXPECT_CALL(stream_info, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info.filter_state_));
  filter->setDecoderFilterCallbacks(callbacks);

  Http::TestRequestHeaderMapImpl request_headers{};
  EXPECT_LOG_CONTAINS("info", "filter state object first destroyed", {
    EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(request_headers, false));
  });
  EXPECT_NE(stream_info.filter_state_->getDataReadOnlyGeneric("go_object"), nullptr);
  EXPECT_NE(stream_info.filter_state_->getDataReadOnlyGeneric("go_plain_object"), nullptr);

  EXPECT_LOG_CONTAINS_ALL_OF(Envoy::ExpectedLogMessages({
                                 {"info", "filter state object second destroyed"},
                                 {"error", "filter state object destructor panic"},
                             }),
                             { stream_info.filter_state_.reset(); });
}

// The "destroy_logging" filter of the Rust test module logs when it is dropped, which makes the
// point at which Envoy destroys the in-module filter observable.
class DynamicModuleHttpFilterDestroyTest : public testing::Test {
public:
  DynamicModuleHttpFilterConfigSharedPtr newFilterConfig() {
    auto dynamic_module = newDynamicModule(testSharedObjectPath("http", "rust"), false);
    EXPECT_OK(dynamic_module);
    auto filter_config_or_status = newDynamicModuleHttpFilterConfig(
        "destroy_logging", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
        *stats_store_.createScope(""), context_);
    EXPECT_OK(filter_config_or_status);
    return filter_config_or_status.value();
  }

  DynamicModuleHttpFilterSharedPtr newFilter() {
    return std::make_shared<DynamicModuleHttpFilter>(newFilterConfig(), stats_store_.symbolTable(),
                                                     0);
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  Stats::IsolatedStoreImpl stats_store_;
};

TEST_F(DynamicModuleHttpFilterDestroyTest, DeferredToDispatcher) {
  auto filter = newFilter();
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  filter->setDecoderFilterCallbacks(callbacks);
  filter->initializeInModuleFilter();

  // A module event hook can tear its own filter chain down, so onDestroy() must hand the in-module
  // filter to the dispatcher instead of destroying it underneath that hook.
  EXPECT_LOG_NOT_CONTAINS("info", "destroy_logging filter dropped", { filter->onDestroy(); });
  EXPECT_EQ(1, callbacks.dispatcher_.to_delete_.size());

  // The filter chain calls onDestroy() once, but a second call must not queue a second destroy.
  filter->onDestroy();
  EXPECT_EQ(1, callbacks.dispatcher_.to_delete_.size());

  // The pending destroy owns this filter too, so releasing the filter chain's reference leaves the
  // module free to call back in until the dispatcher runs the deletion.
  DynamicModuleHttpFilterWeakPtr weak_filter = filter;
  filter.reset();
  EXPECT_FALSE(weak_filter.expired());

  EXPECT_LOG_CONTAINS_N_TIMES("info", "destroy_logging filter dropped", 1,
                              { callbacks.dispatcher_.to_delete_.clear(); });
  EXPECT_TRUE(weak_filter.expired());
}

TEST_F(DynamicModuleHttpFilterDestroyTest, InlineWithoutDispatcher) {
  auto filter = newFilter();
  filter->initializeInModuleFilter();

  // A filter that never reached a chain has no dispatcher to defer to, so the in-module filter is
  // destroyed inline from the destructor.
  EXPECT_LOG_CONTAINS_N_TIMES("info", "destroy_logging filter dropped", 1, { filter.reset(); });
}

TEST_F(DynamicModuleHttpFilterDestroyTest, InlineWhenNotSharedOwned) {
  DynamicModuleHttpFilter filter{newFilterConfig(), stats_store_.symbolTable(), 0};
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  filter.setDecoderFilterCallbacks(callbacks);
  filter.initializeInModuleFilter();

  // Deferring hands the dispatcher a reference to this filter, so a filter that is not owned by a
  // shared_ptr has to destroy the in-module filter inline even though a dispatcher is available.
  EXPECT_LOG_CONTAINS_N_TIMES("info", "destroy_logging filter dropped", 1, { filter.onDestroy(); });
  EXPECT_TRUE(callbacks.dispatcher_.to_delete_.empty());
}

TEST_P(DynamicModuleHttpLanguageTests, SocketOptionCallbacks) {
  const std::string filter_name = "socket_option_callbacks";
  const std::string filter_config = "";

  auto dynamic_module = newDynamicModule(testSharedObjectPath("http", GetParam()), false);
  EXPECT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_store.createScope(""), context);
  ASSERT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_store.symbolTable(), 0);
  filter->initializeInModuleFilter();

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  Http::TestRequestHeaderMapImpl request_headers{{}};
  EXPECT_CALL(callbacks, requestHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<RequestHeaderMap>(request_headers)));
  filter->setDecoderFilterCallbacks(callbacks);

  EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(request_headers, false));
  EXPECT_EQ(request_headers.get_("x-socket-option-callbacks"), "true");

  filter->onDestroy();
}

TEST_P(DynamicModuleHttpLanguageTests, SpanCallbacks) {
  const std::string filter_name = "span_callbacks";
  const std::string filter_config = "";

  auto dynamic_module = newDynamicModule(testSharedObjectPath("http", GetParam()), false);
  EXPECT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_store.createScope(""), context);
  ASSERT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_store.symbolTable(), 0);
  filter->initializeInModuleFilter();

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<Tracing::MockSpan> span;
  auto* child_span = new NiceMock<Tracing::MockSpan>();
  EXPECT_CALL(callbacks, activeSpan()).WillRepeatedly(testing::ReturnRef(span));
  EXPECT_CALL(span, setTag("key", "value"));
  EXPECT_CALL(span, setTag("batch.key1", "batch.value1"));
  EXPECT_CALL(span, setTag("batch.key2", "batch.value2"));
  EXPECT_CALL(span, setOperation("operation"));
  EXPECT_CALL(span, log(_, "event"));
  EXPECT_CALL(span, setSampled(true));
  // The disable_local_decision SDK wrapper is Rust-only, so scope this expectation to the rust
  // parameterization like the other language guards in the dynamic_modules integration tests.
  if (GetParam() == "rust") {
    EXPECT_CALL(span, disableLocalDecision());
  }
  EXPECT_CALL(span, getBaggage("key")).WillOnce(testing::Return(""));
  EXPECT_CALL(span, setBaggage("key", "value"));
  EXPECT_CALL(span, getTraceId()).WillOnce(testing::Return("trace-id"));
  EXPECT_CALL(span, getSpanId()).WillOnce(testing::Return("span-id"));
  EXPECT_CALL(span, exportedSpan()).WillOnce(testing::Return(true));
  EXPECT_CALL(span, spawnChild_(_, "child", _)).WillOnce(testing::Return(child_span));
  EXPECT_CALL(*child_span, setTag("child-key", "child-value"));
  EXPECT_CALL(*child_span, finishSpan());
  Http::TestRequestHeaderMapImpl request_headers{{}};
  EXPECT_CALL(callbacks, requestHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<RequestHeaderMap>(request_headers)));
  filter->setDecoderFilterCallbacks(callbacks);

  EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(request_headers, false));
  EXPECT_EQ(request_headers.get_("x-span-callbacks"), "true");
  EXPECT_EQ(request_headers.get_("x-span-sampled"), "true");

  filter->onDestroy();
}

TEST_P(DynamicModuleHttpLanguageTests, SpanAcrossCallbacks) {
  const std::string filter_name = "span_across_callbacks";
  const std::string filter_config = "";

  auto dynamic_module = newDynamicModule(testSharedObjectPath("http", GetParam()), false);
  EXPECT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_store.createScope(""), context);
  ASSERT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_store.symbolTable(), 0);
  filter->initializeInModuleFilter();

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  NiceMock<Tracing::MockSpan> span;
  auto* child_span = new NiceMock<Tracing::MockSpan>();
  EXPECT_CALL(callbacks, activeSpan()).WillRepeatedly(testing::ReturnRef(span));
  EXPECT_CALL(span, spawnChild_(_, "child", _)).WillOnce(testing::Return(child_span));
  Http::TestRequestHeaderMapImpl request_headers{{}};
  EXPECT_CALL(callbacks, requestHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<RequestHeaderMap>(request_headers)));
  filter->setDecoderFilterCallbacks(callbacks);

  // The first event hook spawns and stores the child span. It must not be tagged or finished yet.
  EXPECT_CALL(*child_span, setTag(_, _)).Times(0);
  EXPECT_CALL(*child_span, finishSpan()).Times(0);
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(request_headers, false));
  EXPECT_EQ(request_headers.get_("x-span-stored"), "true");
  testing::Mock::VerifyAndClearExpectations(child_span);

  // The stored child span is finished in a later event hook, proving it outlived the first one.
  EXPECT_CALL(*child_span, setTag("child-key", "child-value"));
  EXPECT_CALL(*child_span, finishSpan());
  Http::TestRequestTrailerMapImpl request_trailers{};
  EXPECT_EQ(FilterTrailersStatus::Continue, filter->decodeTrailers(request_trailers));

  filter->onDestroy();
}

TEST_P(DynamicModuleHttpLanguageTests, DownstreamDirectRemoteAddress) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto dynamic_module = newDynamicModule(testSharedObjectPath("http", GetParam()), false);
  ASSERT_OK(dynamic_module);
  auto filter_config_or_status = newDynamicModuleHttpFilterConfig(
      "downstream_direct_remote_address", "", DefaultMetricsNamespace, false,
      std::move(dynamic_module.value()), *stats_store.createScope(""), context);
  ASSERT_OK(filter_config_or_status);

  for (const std::string address : {"192.0.2.40:54321", "[2001:db8::40]:54321", ""}) {
    SCOPED_TRACE(address);
    auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                            stats_store.symbolTable(), 0);
    filter->initializeInModuleFilter();

    NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
    testing::StrictMock<StreamInfo::MockStreamInfo> stream_info;
    stream_info.downstream_connection_info_provider_->setRemoteAddress(
        Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 0));
    stream_info.downstream_connection_info_provider_->setDirectRemoteAddressForTest(
        address.empty() ? nullptr : Network::Utility::parseInternetAddressAndPortNoThrow(address));
    EXPECT_CALL(callbacks, streamInfo()).WillOnce(testing::ReturnRef(stream_info));
    EXPECT_CALL(stream_info, downstreamAddressProvider())
        .WillOnce(testing::ReturnRef(*stream_info.downstream_connection_info_provider_));
    Http::TestRequestHeaderMapImpl request_headers{};
    EXPECT_CALL(callbacks, requestHeaders())
        .WillRepeatedly(testing::Return(makeOptRef<RequestHeaderMap>(request_headers)));
    filter->setDecoderFilterCallbacks(callbacks);

    EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(request_headers, true));
    EXPECT_EQ(request_headers.get_("x-downstream-peer"), address.empty() ? "unavailable" : address);
    filter->onDestroy();
  }
}

TEST_P(DynamicModuleHttpLanguageTests, ClusterCallbacks) {
  const std::string filter_name = "cluster_callbacks";
  const std::string filter_config = "";

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Upstream::MockClusterManager cluster_manager;
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));
  EXPECT_CALL(cluster_manager, getThreadLocalCluster("fake_cluster"))
      .WillRepeatedly(testing::Return(&thread_local_cluster));
  auto* mock_host_set = thread_local_cluster.cluster_.priority_set_.getMockHostSet(0);
  mock_host_set->hosts_.resize(3);
  mock_host_set->healthy_hosts_.resize(2);
  mock_host_set->degraded_hosts_.resize(1);

  auto dynamic_module = newDynamicModule(testSharedObjectPath("http", GetParam()), false);
  EXPECT_OK(dynamic_module);

  Stats::IsolatedStoreImpl stats_store;
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_store.createScope(""), context);
  ASSERT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_store.symbolTable(), 0);
  filter->initializeInModuleFilter();

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  std::string cluster_name = "fake_cluster";
  EXPECT_CALL(*callbacks.cluster_info_, name()).WillRepeatedly(testing::ReturnRef(cluster_name));
  EXPECT_CALL(callbacks, setUpstreamOverrideHost(_))
      .WillOnce([](Upstream::LoadBalancerContext::OverrideHost override_host) {
        EXPECT_EQ(override_host.host, "127.0.0.1:1");
        EXPECT_FALSE(override_host.strict);
      });
  Http::TestRequestHeaderMapImpl request_headers{{}};
  EXPECT_CALL(callbacks, requestHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<RequestHeaderMap>(request_headers)));
  filter->setDecoderFilterCallbacks(callbacks);

  EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(request_headers, false));
  EXPECT_EQ(request_headers.get_("x-cluster-callbacks"), "true");

  filter->onDestroy();
}

TEST_P(DynamicModuleTestLanguages, WillNotMoveDataAutomatically) {
  const std::string filter_name = "foo";
  const std::string filter_config = "bar";

  const auto language = GetParam();
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", language), false);
  EXPECT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config,
          Envoy::Extensions::DynamicModules::HttpFilters::DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_store.createScope(""), context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_store.symbolTable(), 0);
  filter->initializeInModuleFilter();

  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter->setDecoderFilterCallbacks(decoder_callbacks);
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;
  filter->setEncoderFilterCallbacks(encoder_callbacks);

  TestRequestHeaderMapImpl headers{{}};
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffered_request_data("buffered data");
  EXPECT_CALL(decoder_callbacks, addDecodedData(_, _)).Times(0); // should not be called.

  Buffer::OwnedImpl new_request_data1("new data 1"); // 10 bytes
  EXPECT_EQ(FilterDataStatus::Continue, filter->decodeData(new_request_data1, false));
  EXPECT_EQ(10U, new_request_data1.length());
  Buffer::OwnedImpl new_request_data2("new data 2"); // 10 bytes
  EXPECT_EQ(FilterDataStatus::Continue, filter->decodeData(new_request_data2, true));
  EXPECT_EQ(10U, new_request_data2.length());

  // Complete response lifecycle (needed for Rust no_op module lifecycle assertions).
  TestResponseHeaderMapImpl response_headers{{}};
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->encodeHeaders(response_headers, false));

  Buffer::OwnedImpl buffered_response_data("buffered data");
  EXPECT_CALL(encoder_callbacks, addEncodedData(_, _)).Times(0); // should not be called.

  Buffer::OwnedImpl new_response_data1("new data 1"); // 10 bytes
  EXPECT_EQ(FilterDataStatus::Continue, filter->encodeData(new_response_data1, false));
  EXPECT_EQ(10U, new_response_data1.length());
  Buffer::OwnedImpl new_response_data2("new data 2"); // 10 bytes
  EXPECT_EQ(FilterDataStatus::Continue, filter->encodeData(new_response_data2, true));
  EXPECT_EQ(10U, new_response_data2.length());

  filter->onStreamComplete();
  filter->onDestroy();
}

TEST_P(DynamicModuleHttpLanguageTests, BodyCallbacks) {
  const std::string filter_name = "body_callbacks";
  const std::string filter_config = "";
  // TODO: Add non-Rust test program once we have non-Rust SDK.
  auto dynamic_module = newDynamicModule(testSharedObjectPath("http", GetParam()), false);
  if (!dynamic_module.ok()) {
    ENVOY_LOG_MISC(debug, "Failed to load dynamic module: {}", dynamic_module.status().message());
  }
  EXPECT_OK(dynamic_module);

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();

  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;
  filter->setDecoderFilterCallbacks(decoder_callbacks);
  filter->setEncoderFilterCallbacks(encoder_callbacks);
  Buffer::OwnedImpl request_body;
  EXPECT_CALL(decoder_callbacks, decodingBuffer()).WillRepeatedly(testing::Return(&request_body));
  Buffer::OwnedImpl response_body;
  EXPECT_CALL(encoder_callbacks, encodingBuffer()).WillRepeatedly(testing::Return(&response_body));
  EXPECT_CALL(decoder_callbacks, modifyDecodingBuffer(_))
      .WillRepeatedly(
          [&](std::function<void(Buffer::Instance&)> callback) -> void { callback(request_body); });
  EXPECT_CALL(encoder_callbacks, modifyEncodingBuffer(_))
      .WillRepeatedly([&](std::function<void(Buffer::Instance&)> callback) -> void {
        callback(response_body);
      });

  request_body.add("nice");
  filter->decodeData(request_body, false);
  EXPECT_EQ(request_body.toString(), "foo");
  request_body.drain(request_body.length());
  request_body.add("nice");
  filter->decodeData(request_body, false);
  EXPECT_EQ(request_body.toString(), "foo");
  request_body.drain(request_body.length());
  request_body.add("nice");
  filter->decodeData(request_body, true);
  EXPECT_EQ(request_body.toString(), "fooend");

  response_body.add("cool");
  filter->encodeData(response_body, false);
  EXPECT_EQ(response_body.toString(), "bar");
  response_body.drain(response_body.length());
  response_body.add("cool");
  filter->encodeData(response_body, false);
  EXPECT_EQ(response_body.toString(), "bar");
  response_body.drain(response_body.length());
  response_body.add("cool");
  filter->encodeData(response_body, true);
  EXPECT_EQ(response_body.toString(), "barend");
}

TEST_P(DynamicModuleHttpLanguageTests, HttpFilterHttpCallout_non_existing_cluster) {
  const std::string filter_name = "http_callouts";
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  NiceMock<Server::MockOptions> options;
  ON_CALL(options, concurrency()).WillByDefault(testing::Return(1));
  ON_CALL(context, options()).WillByDefault(testing::ReturnRef(options));
  ScopedThreadLocalServerContextSetter setter(context);

  // TODO: Add non-Rust test program once we have non-Rust SDK.
  auto dynamic_module =
      newDynamicModule(testSharedObjectPath("http_integration_test", GetParam()), false);
  if (!dynamic_module.ok()) {
    ENVOY_LOG_MISC(debug, "Failed to load dynamic module: {}", dynamic_module.status().message());
  }
  EXPECT_OK(dynamic_module);
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");
  Upstream::MockClusterManager cluster_manager;
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(&thread_local_cluster));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  const std::string filter_config = "non_existent_cluster";
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(absl::string_view{filter_config}))
      .WillOnce(testing::Return(nullptr));
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();
  filter->setDecoderFilterCallbacks(callbacks);
  EXPECT_CALL(callbacks, sendLocalReply(Http::Code::InternalServerError, _, _, _, _));
  EXPECT_CALL(callbacks, encodeHeaders_(_, true));

  TestRequestHeaderMapImpl headers{{}};
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->decodeHeaders(headers, false));
}

TEST_P(DynamicModuleHttpLanguageTests, HttpFilterHttpCallout_immediate_failing_cluster) {
  const std::string filter_name = "http_callouts";
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  NiceMock<Server::MockOptions> options;
  ON_CALL(options, concurrency()).WillByDefault(testing::Return(1));
  ON_CALL(context, options()).WillByDefault(testing::ReturnRef(options));
  ScopedThreadLocalServerContextSetter setter(context);

  // TODO: Add non-Rust test program once we have non-Rust SDK.
  auto dynamic_module =
      newDynamicModule(testSharedObjectPath("http_integration_test", GetParam()), false);
  if (!dynamic_module.ok()) {
    ENVOY_LOG_MISC(debug, "Failed to load dynamic module: {}", dynamic_module.status().message());
  }
  EXPECT_OK(dynamic_module);

  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");
  Upstream::MockClusterManager cluster_manager;
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(&thread_local_cluster));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  const std::string filter_config = "immediate_failing_cluster";
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  std::shared_ptr<Upstream::MockThreadLocalCluster> cluster =
      std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(absl::string_view{filter_config}))
      .WillOnce(testing::Return(cluster.get()));

  EXPECT_CALL(cluster->async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        testing::NiceMock<Http::MockAsyncClientRequest> req{
            &cluster->async_client_}; // This is not used, just for making compiler happy.
        // Simulate immediate failure where onFailure is called inline.
        callbacks.onFailure(req, Http::AsyncClient::FailureReason::Reset);
        return nullptr;
      });

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();
  filter->setDecoderFilterCallbacks(callbacks);
  EXPECT_CALL(callbacks, sendLocalReply(Http::Code::InternalServerError, _, _, _, _));
  EXPECT_CALL(callbacks, encodeHeaders_(_, true));

  TestRequestHeaderMapImpl headers{{}};
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->decodeHeaders(headers, false));
}

TEST_P(DynamicModuleHttpLanguageTests, HttpFilterHttpCallout_success) {
  const std::string filter_name = "http_callouts";
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  NiceMock<Server::MockOptions> options;
  ON_CALL(options, concurrency()).WillByDefault(testing::Return(1));
  ON_CALL(context, options()).WillByDefault(testing::ReturnRef(options));
  ScopedThreadLocalServerContextSetter setter(context);

  // TODO: Add non-Rust test program once we have non-Rust SDK.
  auto dynamic_module =
      newDynamicModule(testSharedObjectPath("http_integration_test", GetParam()), false);
  if (!dynamic_module.ok()) {
    ENVOY_LOG_MISC(debug, "Failed to load dynamic module: {}", dynamic_module.status().message());
  }
  EXPECT_OK(dynamic_module);

  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");
  Upstream::MockClusterManager cluster_manager;
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(&thread_local_cluster));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  const std::string filter_config = "success_cluster";
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  std::shared_ptr<Upstream::MockThreadLocalCluster> cluster =
      std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(absl::string_view{filter_config}))
      .WillRepeatedly(testing::Return(cluster.get()));

  NiceMock<Http::MockAsyncClientRequest> request(&cluster->async_client_);
  Http::AsyncClient::Callbacks* callbacks_captured = nullptr;
  EXPECT_CALL(cluster->async_client_, send_(_, _, _))
      .WillOnce(
          [&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& callbacks,
              const Http::AsyncClient::RequestOptions& option) -> Http::AsyncClient::Request* {
            EXPECT_EQ(message->headers().Path()->value().getStringView(), "/");
            EXPECT_EQ(message->headers().Method()->value().getStringView(), "GET");
            EXPECT_EQ(message->headers().Host()->value().getStringView(), "example.com");
            EXPECT_EQ(message->body().toString(), "http_callout_body");
            EXPECT_EQ(option.timeout.value(), std::chrono::milliseconds(1000));
            callbacks_captured = &callbacks;
            return &request;
          });

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();
  filter->setDecoderFilterCallbacks(callbacks);
  EXPECT_CALL(callbacks, sendLocalReply(Http::Code::OK, _, _, _, _));
  EXPECT_CALL(callbacks, encodeHeaders_(_, false));
  EXPECT_CALL(callbacks, encodeData(_, true));

  TestRequestHeaderMapImpl headers{{}};
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->decodeHeaders(headers, false));

  testing::NiceMock<Http::MockAsyncClientRequest> req{
      &cluster->async_client_}; // This is not used, just for making compiler happy.
  Http::ResponseHeaderMapPtr resp_headers(new Http::TestResponseHeaderMapImpl({
      {"some_header", "some_value"},
  }));
  Http::ResponseMessagePtr response(new Http::ResponseMessageImpl(std::move(resp_headers)));
  response->body().add("response_body_from_callout");

  EXPECT_TRUE(callbacks_captured);
  callbacks_captured->onSuccess(req, std::move(response));
}

TEST_P(DynamicModuleHttpLanguageTests, HttpFilterHttpCallout_resetting) {
  const std::string filter_name = "http_callouts";
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  NiceMock<Server::MockOptions> options;
  ON_CALL(options, concurrency()).WillByDefault(testing::Return(1));
  ON_CALL(context, options()).WillByDefault(testing::ReturnRef(options));
  ScopedThreadLocalServerContextSetter setter(context);

  // TODO: Add non-Rust test program once we have non-Rust SDK.
  auto dynamic_module =
      newDynamicModule(testSharedObjectPath("http_integration_test", GetParam()), false);
  if (!dynamic_module.ok()) {
    ENVOY_LOG_MISC(debug, "Failed to load dynamic module: {}", dynamic_module.status().message());
  }
  EXPECT_OK(dynamic_module);

  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");
  Upstream::MockClusterManager cluster_manager;
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(&thread_local_cluster));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  const std::string filter_config = "resetting_cluster";
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  std::shared_ptr<Upstream::MockThreadLocalCluster> cluster =
      std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(absl::string_view{filter_config}))
      .WillRepeatedly(testing::Return(cluster.get()));

  // The failure reaches the module from a posted callback, which does nothing once the filter is
  // destroyed or released.
  filter_config_or_status.value()->on_http_filter_http_callout_done_ = testHttpCalloutDone;
  for (const absl::string_view teardown : {"none", "destroy", "release"}) {
    test_hook_calls = 0;
    NiceMock<Http::MockAsyncClientRequest> request(&cluster->async_client_);
    Http::AsyncClient::Callbacks* callbacks_captured = nullptr;
    EXPECT_CALL(cluster->async_client_, send_(_, _, _))
        .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                      const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
          callbacks_captured = &callbacks;
          return &request;
        });

    auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                            stats_scope->symbolTable(), 0);
    filter->initializeInModuleFilter();
    NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
    filter->setDecoderFilterCallbacks(decoder_callbacks);

    TestRequestHeaderMapImpl headers{{}};
    EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->decodeHeaders(headers, false));

    testing::NiceMock<Http::MockAsyncClientRequest> req{
        &cluster->async_client_}; // This is not used, just for making compiler happy.
    EXPECT_TRUE(callbacks_captured);
    Event::PostCb posted_cb;
    EXPECT_CALL(decoder_callbacks.dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
      posted_cb = std::move(cb);
    });
    callbacks_captured->onFailure(req, Http::AsyncClient::FailureReason::Reset);
    ASSERT_NE(nullptr, posted_cb);
    std::weak_ptr<DynamicModuleHttpFilter> weak_filter = filter;
    if (teardown != "none") {
      filter->onDestroy();
    }
    if (teardown == "release") {
      // The deferred destroy hook holds the filter until the deferred delete list is cleared.
      filter.reset();
      decoder_callbacks.dispatcher_.clearDeferredDeleteList();
      ASSERT_TRUE(weak_filter.expired());
    }
    EXPECT_EQ(0, test_hook_calls);
    posted_cb();
    EXPECT_EQ(teardown == "none" ? 1 : 0, test_hook_calls) << teardown;
    if (teardown == "none") {
      EXPECT_EQ(1, test_hook_last_id);
      EXPECT_EQ(envoy_dynamic_module_type_http_callout_result_Reset, test_hook_last_result);
    }
  }
}

// Config-context callout tests. The module initiates an HTTP callout during
// on_http_filter_config_new, and subsequent filter requests check the result.

TEST_P(DynamicModuleHttpLanguageTests, HttpFilterConfigHttpCallout_success) {
  const std::string filter_name = "http_config_callout";
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  NiceMock<Server::MockOptions> options;
  ON_CALL(options, concurrency()).WillByDefault(testing::Return(1));
  ON_CALL(context, options()).WillByDefault(testing::ReturnRef(options));
  ScopedThreadLocalServerContextSetter setter(context);

  auto dynamic_module =
      newDynamicModule(testSharedObjectPath("http_integration_test", GetParam()), false);
  EXPECT_OK(dynamic_module);

  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");
  Upstream::MockClusterManager cluster_manager;
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(&thread_local_cluster));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  // The config-level callout target cluster.
  const std::string filter_config = "success_cluster";
  std::shared_ptr<Upstream::MockThreadLocalCluster> cluster =
      std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(absl::string_view{filter_config}))
      .WillRepeatedly(testing::Return(cluster.get()));

  // Capture the async client callback that will be triggered during config creation.
  Http::AsyncClient::Callbacks* config_callbacks_captured = nullptr;
  NiceMock<Http::MockAsyncClientRequest> config_request(&cluster->async_client_);
  EXPECT_CALL(cluster->async_client_, send_(_, _, _))
      .WillOnce(
          [&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& callbacks,
              const Http::AsyncClient::RequestOptions& option) -> Http::AsyncClient::Request* {
            EXPECT_EQ(message->headers().Path()->value().getStringView(), "/config-init");
            EXPECT_EQ(message->headers().Method()->value().getStringView(), "GET");
            EXPECT_EQ(message->headers().Host()->value().getStringView(), "example.com");
            EXPECT_EQ(option.timeout.value(), std::chrono::milliseconds(1000));
            config_callbacks_captured = &callbacks;
            return &config_request;
          });

  // Config creation triggers the callout.
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_scope, context);
  EXPECT_OK(filter_config_or_status);
  EXPECT_TRUE(config_callbacks_captured);

  // Simulate the config callout response. This calls on_http_filter_config_http_callout_done.
  Http::ResponseHeaderMapPtr resp_headers(
      new Http::TestResponseHeaderMapImpl({{"x-callout-response", "ok"}}));
  Http::ResponseMessagePtr response(new Http::ResponseMessageImpl(std::move(resp_headers)));
  response->body().add("config_callout_body");
  NiceMock<Http::MockAsyncClientRequest> req{&cluster->async_client_};
  config_callbacks_captured->onSuccess(req, std::move(response));

  // Now create a filter. The filter should see callout_done=true and respond with 200.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();
  filter->setDecoderFilterCallbacks(callbacks);
  EXPECT_CALL(callbacks, sendLocalReply(Http::Code::OK, _, _, _, _));
  EXPECT_CALL(callbacks, encodeHeaders_(_, true));

  TestRequestHeaderMapImpl headers{{}};
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->decodeHeaders(headers, false));
}

TEST_P(DynamicModuleHttpLanguageTests, HttpFilterConfigHttpCallout_failing) {
  const std::string filter_name = "http_config_callout";
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  NiceMock<Server::MockOptions> options;
  ON_CALL(options, concurrency()).WillByDefault(testing::Return(1));
  ON_CALL(context, options()).WillByDefault(testing::ReturnRef(options));
  ScopedThreadLocalServerContextSetter setter(context);

  auto dynamic_module =
      newDynamicModule(testSharedObjectPath("http_integration_test", GetParam()), false);
  EXPECT_OK(dynamic_module);

  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");
  Upstream::MockClusterManager cluster_manager;
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(&thread_local_cluster));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  const std::string filter_config = "failing_cluster";
  std::shared_ptr<Upstream::MockThreadLocalCluster> cluster =
      std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(absl::string_view{filter_config}))
      .WillRepeatedly(testing::Return(cluster.get()));

  Http::AsyncClient::Callbacks* config_callbacks_captured = nullptr;
  NiceMock<Http::MockAsyncClientRequest> config_request(&cluster->async_client_);
  EXPECT_CALL(cluster->async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        config_callbacks_captured = &callbacks;
        return &config_request;
      });

  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_scope, context);
  EXPECT_OK(filter_config_or_status);
  EXPECT_TRUE(config_callbacks_captured);

  // Simulate a callout failure.
  NiceMock<Http::MockAsyncClientRequest> req{&cluster->async_client_};
  config_callbacks_captured->onFailure(req, Http::AsyncClient::FailureReason::Reset);

  // The filter should see callout_done=false and respond with 503.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();
  filter->setDecoderFilterCallbacks(callbacks);
  EXPECT_CALL(callbacks, sendLocalReply(Http::Code::ServiceUnavailable, _, _, _, _));
  EXPECT_CALL(callbacks, encodeHeaders_(_, true));

  TestRequestHeaderMapImpl headers{{}};
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->decodeHeaders(headers, false));
}

TEST_P(DynamicModuleHttpLanguageTests, HttpFilterConfigHttpStream_success) {
  const std::string filter_name = "http_config_stream";
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  NiceMock<Server::MockOptions> options;
  ON_CALL(options, concurrency()).WillByDefault(testing::Return(1));
  ON_CALL(context, options()).WillByDefault(testing::ReturnRef(options));
  ScopedThreadLocalServerContextSetter setter(context);

  auto dynamic_module =
      newDynamicModule(testSharedObjectPath("http_integration_test", GetParam()), false);
  EXPECT_OK(dynamic_module);

  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");
  Upstream::MockClusterManager cluster_manager;
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(&thread_local_cluster));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  const std::string filter_config = "stream_cluster";
  std::shared_ptr<Upstream::MockThreadLocalCluster> cluster =
      std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(absl::string_view{filter_config}))
      .WillRepeatedly(testing::Return(cluster.get()));

  // Capture the stream callbacks triggered during config creation.
  Http::AsyncClient::StreamCallbacks* stream_callbacks_captured = nullptr;
  NiceMock<Http::MockAsyncClientStream> stream;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& callbacks,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        stream_callbacks_captured = &callbacks;
        return &stream;
      });
  // expect the initial headers to be sent on the stream
  EXPECT_CALL(stream, sendHeaders(_, true));

  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_scope, context);
  EXPECT_OK(filter_config_or_status);
  EXPECT_TRUE(stream_callbacks_captured);

  // Deliver response headers then complete the stream.
  Http::ResponseHeaderMapPtr resp_headers(
      new Http::TestResponseHeaderMapImpl({{"x-stream-response", "ok"}}));
  stream_callbacks_captured->onHeaders(std::move(resp_headers), false);
  stream_callbacks_captured->onComplete();

  // Filter should see stream_done=true and respond with 200.
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();
  filter->setDecoderFilterCallbacks(callbacks);
  EXPECT_CALL(callbacks, sendLocalReply(Http::Code::OK, _, _, _, _));
  EXPECT_CALL(callbacks, encodeHeaders_(_, true));

  TestRequestHeaderMapImpl headers{{}};
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->decodeHeaders(headers, false));
}

// A config stream reset reaches the module from a posted callback, which does nothing once the
// config is destroyed or has no reset hook. A reset by the module before then reaches it inline.
TEST_P(DynamicModuleHttpLanguageTests, HttpFilterConfigHttpStream_reset) {
  for (const absl::string_view action :
       {"none", "destroy", "module_reset", "no_hook", "module_send"}) {
    NiceMock<Server::Configuration::MockServerFactoryContext> context;
    NiceMock<Server::MockOptions> options;
    ON_CALL(options, concurrency()).WillByDefault(testing::Return(1));
    ON_CALL(context, options()).WillByDefault(testing::ReturnRef(options));
    ScopedThreadLocalServerContextSetter setter(context);

    auto dynamic_module =
        newDynamicModule(testSharedObjectPath("http_integration_test", GetParam()), false);
    EXPECT_OK(dynamic_module);
    Stats::IsolatedStoreImpl stats_store;
    auto stats_scope = stats_store.createScope("");
    Upstream::MockClusterManager cluster_manager;
    std::shared_ptr<Upstream::MockThreadLocalCluster> cluster =
        std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
    EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
        .WillRepeatedly(testing::Return(cluster.get()));
    EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

    Http::AsyncClient::StreamCallbacks* stream_callbacks_captured = nullptr;
    NiceMock<Http::MockAsyncClientStream> stream;
    EXPECT_CALL(cluster->async_client_, start(_, _))
        .WillOnce([&](Http::AsyncClient::StreamCallbacks& callbacks,
                      const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
          stream_callbacks_captured = &callbacks;
          return &stream;
        });
    auto filter_config_or_status =
        Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
            "http_config_stream", "stream_cluster", DefaultMetricsNamespace, false,
            std::move(dynamic_module.value()), *stats_scope, context);
    EXPECT_OK(filter_config_or_status);
    ASSERT_NE(nullptr, stream_callbacks_captured);
    filter_config_or_status.value()->on_http_filter_config_http_stream_reset_ =
        testHttpConfigStreamReset;
    test_hook_calls = 0;

    Event::PostCb posted_cb;
    EXPECT_CALL(cluster->async_client_.dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
      posted_cb = std::move(cb);
    });
    stream_callbacks_captured->onReset();
    ASSERT_NE(nullptr, posted_cb);
    if (action == "module_reset") {
      EXPECT_CALL(stream, reset()).Times(0);
      filter_config_or_status.value()->resetHttpStream(1);
      testing::Mock::VerifyAndClearExpectations(&stream);
    }
    if (action == "destroy") {
      filter_config_or_status = absl::InternalError("destroyed");
    }
    if (action == "no_hook") {
      filter_config_or_status.value()->on_http_filter_config_http_stream_reset_ = nullptr;
    }
    if (action == "module_send") {
      // The sends succeed and drop their contents until the reset is reported.
      EXPECT_CALL(stream, sendData(_, _)).Times(0);
      EXPECT_CALL(stream, sendTrailers(_)).Times(0);
      Buffer::OwnedImpl data("data");
      EXPECT_TRUE(filter_config_or_status.value()->sendStreamData(1, data, false));
      EXPECT_TRUE(filter_config_or_status.value()->sendStreamTrailers(
          1, std::make_unique<Http::TestRequestTrailerMapImpl>()));
      testing::Mock::VerifyAndClearExpectations(&stream);
    }
    const bool reported = action == "none" || action == "module_reset" || action == "module_send";
    EXPECT_EQ(action == "module_reset" ? 1 : 0, test_hook_calls) << action;
    posted_cb();
    EXPECT_EQ(reported ? 1 : 0, test_hook_calls) << action;
    if (reported) {
      EXPECT_EQ(1, test_hook_last_id);
      EXPECT_EQ(envoy_dynamic_module_type_http_stream_reset_reason_LocalReset,
                test_hook_last_result);
    }
    if (action == "no_hook") {
      // The posted report removed the stream, so a reset by the module now does nothing.
      EXPECT_CALL(stream, reset()).Times(0);
      filter_config_or_status.value()->resetHttpStream(1);
    }
  }
}

// A config callout failure reaches the module from a posted callback, which does nothing once the
// config is destroyed.
TEST_P(DynamicModuleHttpLanguageTests, HttpFilterConfigHttpCallout_failingIsPosted) {
  for (const bool destroy_config : {false, true}) {
    NiceMock<Server::Configuration::MockServerFactoryContext> context;
    NiceMock<Server::MockOptions> options;
    ON_CALL(options, concurrency()).WillByDefault(testing::Return(1));
    ON_CALL(context, options()).WillByDefault(testing::ReturnRef(options));
    ScopedThreadLocalServerContextSetter setter(context);

    auto dynamic_module =
        newDynamicModule(testSharedObjectPath("http_integration_test", GetParam()), false);
    EXPECT_OK(dynamic_module);
    Stats::IsolatedStoreImpl stats_store;
    auto stats_scope = stats_store.createScope("");
    Upstream::MockClusterManager cluster_manager;
    std::shared_ptr<Upstream::MockThreadLocalCluster> cluster =
        std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
    EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
        .WillRepeatedly(testing::Return(cluster.get()));
    EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

    Http::AsyncClient::Callbacks* config_callbacks_captured = nullptr;
    NiceMock<Http::MockAsyncClientRequest> config_request(&cluster->async_client_);
    EXPECT_CALL(cluster->async_client_, send_(_, _, _))
        .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                      const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
          config_callbacks_captured = &callbacks;
          return &config_request;
        });
    auto filter_config_or_status =
        Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
            "http_config_callout", "failing_cluster", DefaultMetricsNamespace, false,
            std::move(dynamic_module.value()), *stats_scope, context);
    EXPECT_OK(filter_config_or_status);
    ASSERT_NE(nullptr, config_callbacks_captured);
    filter_config_or_status.value()->on_http_filter_config_http_callout_done_ =
        testHttpConfigCalloutDone;
    test_hook_calls = 0;

    Event::PostCb posted_cb;
    EXPECT_CALL(cluster->async_client_.dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
      posted_cb = std::move(cb);
    });
    NiceMock<Http::MockAsyncClientRequest> req{&cluster->async_client_};
    config_callbacks_captured->onFailure(req, Http::AsyncClient::FailureReason::Reset);
    ASSERT_NE(nullptr, posted_cb);
    if (destroy_config) {
      filter_config_or_status = absl::InternalError("destroyed");
    }
    EXPECT_EQ(0, test_hook_calls);
    posted_cb();
    EXPECT_EQ(destroy_config ? 0 : 1, test_hook_calls);
    if (!destroy_config) {
      EXPECT_EQ(1, test_hook_last_id);
      EXPECT_EQ(envoy_dynamic_module_type_http_callout_result_Reset, test_hook_last_result);
    }
  }
}

// Helper: build a config backed by the "no_op" module (no config-level callbacks registered).
static absl::StatusOr<DynamicModuleHttpFilterConfigSharedPtr>
makeNoOpConfig(NiceMock<Server::Configuration::MockServerFactoryContext>& context,
               Stats::Scope& scope) {
  auto mod = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  if (!mod.ok()) {
    return mod.status();
  }
  return newDynamicModuleHttpFilterConfig("filter", "", DefaultMetricsNamespace, false,
                                          std::move(mod.value()), scope, context);
}

// Test the case where sendHttpCallout fails because the cluster is not found.
TEST(DynamicModuleHttpFilterConfigCalloutTest, SendHttpCalloutClusterNotFound) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_)).WillRepeatedly(testing::Return(nullptr));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  uint64_t id = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  EXPECT_EQ(config->sendHttpCallout(&id, "unknown_cluster", std::move(msg), 1000),
            envoy_dynamic_module_type_http_callout_init_result_ClusterNotFound);
}

// Test the case where sendHttpCallout fails because the async client fails to create a request.
TEST(DynamicModuleHttpFilterConfigCalloutTest, SendHttpCalloutCannotCreateRequest) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  // send_ returns nullptr to simulate CannotCreateRequest.
  NiceMock<Http::MockAsyncClientRequest> req(&cluster->async_client_);
  EXPECT_CALL(cluster->async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        cb.onFailure(req, Http::AsyncClient::FailureReason::Reset);
        return nullptr;
      });

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  uint64_t id = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  EXPECT_EQ(config->sendHttpCallout(&id, "cluster", std::move(msg), 1000),
            envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest);
}

// Test canceling a pending callout.
TEST(DynamicModuleHttpFilterConfigCalloutTest, CancelPendingCallout) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  NiceMock<Http::MockAsyncClientRequest> req(&cluster->async_client_);
  EXPECT_CALL(cluster->async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks&,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        return &req;
      });

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  uint64_t id = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  ASSERT_EQ(config->sendHttpCallout(&id, "cluster", std::move(msg), 1000),
            envoy_dynamic_module_type_http_callout_init_result_Success);

  // Cancel the callout when destroying the config. This should call cancel() on the async client
  // request.
  EXPECT_CALL(req, cancel());
  config.reset();
}

// Test that if the callout succeeds but no callback is registered (no_op module), onSuccess and
// onFailure early return without crashing.
TEST(DynamicModuleHttpFilterConfigCalloutTest, HttpCalloutCallbackOnSuccessNoCallback) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  Http::AsyncClient::Callbacks* captured = nullptr;
  NiceMock<Http::MockAsyncClientRequest> req(&cluster->async_client_);
  EXPECT_CALL(cluster->async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        captured = &cb;
        return &req;
      });

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  uint64_t id = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  ASSERT_EQ(config->sendHttpCallout(&id, "cluster", std::move(msg), 1000),
            envoy_dynamic_module_type_http_callout_init_result_Success);
  ASSERT_NE(captured, nullptr);

  // onSuccess fires. on_http_filter_config_http_callout_done_ is null (no_op module), so this
  // should hit the early-return guard and not crash.
  NiceMock<Http::MockAsyncClientRequest> dummy_req(&cluster->async_client_);
  Http::ResponseHeaderMapPtr resp_headers(new Http::TestResponseHeaderMapImpl({}));
  Http::ResponseMessagePtr response(new Http::ResponseMessageImpl(std::move(resp_headers)));
  captured->onSuccess(dummy_req, std::move(response));
}

// Test that if the callout fails with Reset reason but no callback is registered (no_op module),
// onFailure early returns without crashing.
TEST(DynamicModuleHttpFilterConfigCalloutTest, HttpCalloutCallbackOnFailureResetNoCallback) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  Http::AsyncClient::Callbacks* captured = nullptr;
  NiceMock<Http::MockAsyncClientRequest> req(&cluster->async_client_);
  EXPECT_CALL(cluster->async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        captured = &cb;
        return &req;
      });

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  uint64_t id = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  ASSERT_EQ(config->sendHttpCallout(&id, "cluster", std::move(msg), 1000),
            envoy_dynamic_module_type_http_callout_init_result_Success);
  ASSERT_NE(captured, nullptr);

  // onFailure fires with Reset. on_http_filter_config_http_callout_done_ is null → early return.
  NiceMock<Http::MockAsyncClientRequest> dummy_req(&cluster->async_client_);
  captured->onFailure(dummy_req, Http::AsyncClient::FailureReason::Reset);
}

TEST(DynamicModuleHttpFilterConfigStreamTest, StartHttpStreamClusterNotFound) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_)).WillRepeatedly(testing::Return(nullptr));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  uint64_t sid = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  EXPECT_EQ(config->startHttpStream(&sid, "unknown_cluster", std::move(msg), false, 1000),
            envoy_dynamic_module_type_http_callout_init_result_ClusterNotFound);
}

TEST(DynamicModuleHttpFilterConfigStreamTest, StartHttpStreamMissingRequiredHeaders) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  // Message missing :path header.
  uint64_t sid = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{{":method", "GET"},
                                                                 {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  EXPECT_EQ(config->startHttpStream(&sid, "cluster", std::move(msg), false, 1000),
            envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders);
}

TEST(DynamicModuleHttpFilterConfigStreamTest, StartHttpStreamCannotCreateRequest) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([](Http::AsyncClient::StreamCallbacks&,
                   const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        return nullptr;
      });

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  uint64_t sid = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  EXPECT_EQ(config->startHttpStream(&sid, "cluster", std::move(msg), false, 1000),
            envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest);
}

// Test startHttpStream with a request body: verifies sendHeaders(false) then sendData is called.
TEST(DynamicModuleHttpFilterConfigStreamTest, StartHttpStreamWithBody) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(context, mainThreadDispatcher()).WillRepeatedly(testing::ReturnRef(dispatcher));

  Http::AsyncClient::StreamCallbacks* captured_cb = nullptr;
  NiceMock<Http::MockAsyncClientStream> stream;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& cb,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_cb = &cb;
        return &stream;
      });
  EXPECT_CALL(stream, sendHeaders(_, false));
  EXPECT_CALL(stream, sendData(_, true));

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  uint64_t sid = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "POST"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  msg->body().add("request body");
  EXPECT_EQ(config->startHttpStream(&sid, "cluster", std::move(msg), true, 1000),
            envoy_dynamic_module_type_http_callout_init_result_Success);
  EXPECT_NE(sid, 0u);
  captured_cb->onComplete();
}

// Test inline reset during sendHeaders.
TEST(DynamicModuleHttpFilterConfigStreamTest, StartHttpStreamInlineResetOnHeaders) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  NiceMock<Http::MockAsyncClientStream> stream;
  Http::AsyncClient::StreamCallbacks* captured_cb = nullptr;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& callbacks,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_cb = &callbacks;
        return &stream;
      });

  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(context, mainThreadDispatcher()).WillRepeatedly(testing::ReturnRef(dispatcher));

  EXPECT_CALL(stream, sendHeaders(_, true)).WillOnce([&](Http::RequestHeaderMap&, bool) {
    captured_cb->onReset();
  });

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  uint64_t sid = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  EXPECT_EQ(config->startHttpStream(&sid, "cluster", std::move(msg), true, 1000),
            envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest);
}

// Inline reset during sending initial data chunk.
TEST(DynamicModuleHttpFilterConfigStreamTest, StartHttpStreamInlineResetOnData) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  NiceMock<Http::MockAsyncClientStream> stream;
  Http::AsyncClient::StreamCallbacks* captured_cb = nullptr;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& callbacks,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_cb = &callbacks;
        return &stream;
      });

  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(context, mainThreadDispatcher()).WillRepeatedly(testing::ReturnRef(dispatcher));

  EXPECT_CALL(stream, sendHeaders(_, false));
  EXPECT_CALL(stream, sendData(_, true)).WillOnce([&](Buffer::Instance&, bool) {
    captured_cb->onReset();
  });

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  uint64_t sid = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "POST"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  msg->body().add("payload");
  EXPECT_EQ(config->startHttpStream(&sid, "cluster", std::move(msg), true, 1000),
            envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest);
}

// Test inline complete during initialization.
TEST(DynamicModuleHttpFilterConfigStreamTest, StartHttpStreamInlineComplete) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  NiceMock<Http::MockAsyncClientStream> stream;
  Http::AsyncClient::StreamCallbacks* captured_cb = nullptr;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& callbacks,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_cb = &callbacks;
        return &stream;
      });

  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(context, mainThreadDispatcher()).WillRepeatedly(testing::ReturnRef(dispatcher));

  EXPECT_CALL(stream, sendHeaders(_, false));
  EXPECT_CALL(stream, sendData(_, true)).WillOnce([&](Buffer::Instance&, bool) {
    captured_cb->onHeaders(Http::ResponseHeaderMapPtr{new Http::TestResponseHeaderMapImpl({})},
                           false);
    Buffer::OwnedImpl body("response body");
    captured_cb->onData(body, false);
    captured_cb->onTrailers(Http::ResponseTrailerMapPtr{new Http::TestResponseTrailerMapImpl({})});
    captured_cb->onComplete();
  });

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  uint64_t sid = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  msg->body().add("payload");
  EXPECT_EQ(config->startHttpStream(&sid, "cluster", std::move(msg), true, 1000),
            envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest);
}

TEST(DynamicModuleHttpFilterConfigStreamTest, ResetHttpStreamNonExistent) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_)).WillRepeatedly(testing::Return(nullptr));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  // Resetting a non-existent stream should be a no-op and not crash.
  config_or.value()->resetHttpStream(99999);
}

TEST(DynamicModuleHttpFilterConfigStreamTest, ResetHttpStreamExisting) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  NiceMock<Http::MockAsyncClientStream> stream;
  Http::AsyncClient::StreamCallbacks* captured_cb = nullptr;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& callbacks,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_cb = &callbacks;
        return &stream;
      });

  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(context, mainThreadDispatcher()).WillRepeatedly(testing::ReturnRef(dispatcher));

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  uint64_t sid = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  ASSERT_EQ(config->startHttpStream(&sid, "cluster", std::move(msg), false, 1000),
            envoy_dynamic_module_type_http_callout_init_result_Success);

  EXPECT_CALL(stream, reset()).WillOnce([&]() {
    // Simulate the stream being reset, which should trigger the stream callbacks and clean up
    // stream state in the config.
    captured_cb->onReset();
  });
  // The module hears about a reset that it requested before its call returns.
  config->on_http_filter_config_http_stream_reset_ = testHttpConfigStreamReset;
  test_hook_calls = 0;
  EXPECT_CALL(cluster->async_client_.dispatcher_, post(_)).Times(0);
  config->resetHttpStream(sid);
  EXPECT_EQ(1, test_hook_calls);
}

TEST(DynamicModuleHttpFilterConfigStreamTest, CancelPendingStreamCallout) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  NiceMock<Http::MockAsyncClientStream> stream;
  Http::AsyncClient::StreamCallbacks* captured_cb = nullptr;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& callbacks,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_cb = &callbacks;
        return &stream;
      });

  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(context, mainThreadDispatcher()).WillRepeatedly(testing::ReturnRef(dispatcher));

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  uint64_t sid = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  ASSERT_EQ(config->startHttpStream(&sid, "cluster", std::move(msg), false, 1000),
            envoy_dynamic_module_type_http_callout_init_result_Success);

  // Cancel the stream callout when destroying the config. This should call reset() on the async
  // client stream.
  EXPECT_CALL(stream, reset());
  config.reset();
}

TEST(DynamicModuleHttpFilterConfigStreamTest, SendStreamDataNonExistent) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_)).WillRepeatedly(testing::Return(nullptr));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  Buffer::OwnedImpl data("test");
  EXPECT_FALSE(config_or.value()->sendStreamData(99999, data, false));
}

TEST(DynamicModuleHttpFilterConfigStreamTest, SendStreamDataValid) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  NiceMock<Http::MockAsyncClientStream> stream;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks&,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        return &stream;
      });

  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(context, mainThreadDispatcher()).WillRepeatedly(testing::ReturnRef(dispatcher));

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  uint64_t sid = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  ASSERT_EQ(config->startHttpStream(&sid, "cluster", std::move(msg), false, 1000),
            envoy_dynamic_module_type_http_callout_init_result_Success);

  EXPECT_CALL(stream, sendData(_, false));
  Buffer::OwnedImpl data("chunk");
  EXPECT_TRUE(config->sendStreamData(sid, data, false));
}

TEST(DynamicModuleHttpFilterConfigStreamTest, SendStreamTrailersNonExistent) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_)).WillRepeatedly(testing::Return(nullptr));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto trailers = Http::RequestTrailerMapImpl::create();
  EXPECT_FALSE(config_or.value()->sendStreamTrailers(99999, std::move(trailers)));
}

TEST(DynamicModuleHttpFilterConfigStreamTest, SendStreamTrailersValid) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  NiceMock<Http::MockAsyncClientStream> stream;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks&,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        return &stream;
      });

  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(context, mainThreadDispatcher()).WillRepeatedly(testing::ReturnRef(dispatcher));

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  uint64_t sid = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  ASSERT_EQ(config->startHttpStream(&sid, "cluster", std::move(msg), false, 1000),
            envoy_dynamic_module_type_http_callout_init_result_Success);

  EXPECT_CALL(stream, sendTrailers(_));
  auto trailers = Http::RequestTrailerMapImpl::create();
  EXPECT_TRUE(config->sendStreamTrailers(sid, std::move(trailers)));
}

TEST(DynamicModuleHttpFilterConfigStreamTest, StreamCallbackOnHeadersNoCallback) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  Http::AsyncClient::StreamCallbacks* captured_cb = nullptr;
  NiceMock<Http::MockAsyncClientStream> stream;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& cb,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_cb = &cb;
        return &stream;
      });

  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(context, mainThreadDispatcher()).WillRepeatedly(testing::ReturnRef(dispatcher));

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  uint64_t sid = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  ASSERT_EQ(config->startHttpStream(&sid, "cluster", std::move(msg), false, 1000),
            envoy_dynamic_module_type_http_callout_init_result_Success);
  ASSERT_NE(captured_cb, nullptr);

  // onHeaders with no registered callback: should not crash.
  Http::ResponseHeaderMapPtr resp_headers(new Http::TestResponseHeaderMapImpl({}));
  captured_cb->onHeaders(std::move(resp_headers), true);
  captured_cb->onComplete();
}

TEST(DynamicModuleHttpFilterConfigStreamTest, StreamCallbackOnDataNoCallbackAndEmptyData) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  Http::AsyncClient::StreamCallbacks* captured_cb = nullptr;
  NiceMock<Http::MockAsyncClientStream> stream;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& cb,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_cb = &cb;
        return &stream;
      });

  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(context, mainThreadDispatcher()).WillRepeatedly(testing::ReturnRef(dispatcher));

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  uint64_t sid = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  ASSERT_EQ(config->startHttpStream(&sid, "cluster", std::move(msg), false, 1000),
            envoy_dynamic_module_type_http_callout_init_result_Success);
  ASSERT_NE(captured_cb, nullptr);

  Buffer::OwnedImpl empty_data;
  captured_cb->onData(empty_data, false);

  // Non-empty data with no callback: hits the null-callback guard.
  Buffer::OwnedImpl data("body");
  captured_cb->onData(data, true);

  captured_cb->onComplete();
}

TEST(DynamicModuleHttpFilterConfigStreamTest, StreamCallbackOnTrailersNoCallback) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  Http::AsyncClient::StreamCallbacks* captured_cb = nullptr;
  NiceMock<Http::MockAsyncClientStream> stream;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& cb,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_cb = &cb;
        return &stream;
      });

  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(context, mainThreadDispatcher()).WillRepeatedly(testing::ReturnRef(dispatcher));

  auto config_or = makeNoOpConfig(context, *stats_scope);
  ASSERT_OK(config_or);
  auto config = config_or.value();

  uint64_t sid = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  ASSERT_EQ(config->startHttpStream(&sid, "cluster", std::move(msg), false, 1000),
            envoy_dynamic_module_type_http_callout_init_result_Success);
  ASSERT_NE(captured_cb, nullptr);

  // onTrailers with no registered callback: should not crash.
  Http::ResponseTrailerMapPtr trailers(new Http::TestResponseTrailerMapImpl({{"cat", "dog"}}));
  captured_cb->onTrailers(std::move(trailers));
  captured_cb->onComplete();
}

// This test verifies that handling of per-route config is correct in terms of lifetimes.
TEST_P(DynamicModuleHttpLanguageTests, HttpFilterPerRouteConfigLifetimes) {
  const std::string filter_name = "per_route_config";
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  NiceMock<Server::MockOptions> options;
  ON_CALL(options, concurrency()).WillByDefault(testing::Return(1));
  ON_CALL(context, options()).WillByDefault(testing::ReturnRef(options));
  ScopedThreadLocalServerContextSetter setter(context);

  auto dynamic_module =
      newDynamicModule(testSharedObjectPath("http_integration_test", GetParam()), false);
  if (!dynamic_module.ok()) {
    ENVOY_LOG_MISC(debug, "Failed to load dynamic module: {}", dynamic_module.status().message());
  }
  EXPECT_OK(dynamic_module);

  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");
  Upstream::MockClusterManager cluster_manager;
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(&thread_local_cluster));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  const std::string filter_config = "listener config";
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          filter_name, filter_config, DefaultMetricsNamespace, false,
          std::move(dynamic_module.value()), *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  auto dynamic_module_for_route =
      newDynamicModule(testSharedObjectPath("http_integration_test", GetParam()), false);
  if (!dynamic_module.ok()) {
    ENVOY_LOG_MISC(debug, "Failed to load dynamic module: {}", dynamic_module.status().message());
  }
  EXPECT_OK(dynamic_module_for_route);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);

  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;

  filter->setDecoderFilterCallbacks(decoder_callbacks);
  filter->setEncoderFilterCallbacks(encoder_callbacks);
  filter->initializeInModuleFilter();

  // Now simulate a per-route config that is very short lived, and verify that the filter doesn't
  // segfaults if it uses it after after it discarded.
  {
    // do all per-route config in an inner scope to make sure the per-route config is destroyed
    // before the filter response headers is called.
    const std::string route_filter_config_str = "router config";
    auto route_filter_config_or_status =
        Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpPerRouteConfig(
            filter_name, route_filter_config_str, std::move(dynamic_module_for_route.value()),
            context.mainThreadDispatcher());
    EXPECT_OK(route_filter_config_or_status);
    auto route_filter_config = std::move(route_filter_config_or_status.value());

    const Router::RouteSpecificFilterConfig* router_config_ptr = route_filter_config.get();

    EXPECT_CALL(decoder_callbacks, mostSpecificPerFilterConfig())
        .WillOnce(testing::Return(router_config_ptr));

    TestRequestHeaderMapImpl headers{{}};
    EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(headers, true));
    route_filter_config.reset();
  }

  TestResponseHeaderMapImpl response_headers{{}};
  EXPECT_CALL(encoder_callbacks, responseHeaders())
      .WillRepeatedly(testing::Return(makeOptRef<ResponseHeaderMap>(response_headers)));
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->encodeHeaders(response_headers, true));

  // Assert response header is what we expect
  EXPECT_EQ(response_headers.get(Http::LowerCaseString("x-per-route-config-response"))[0]
                ->value()
                .getStringView(),
            "router config");
}

// A per-route configuration released off the main thread defers the module's destroy hook to the
// main dispatcher, because the module may use configuration callbacks that require that thread.
TEST_P(DynamicModuleHttpLanguageTests, HttpFilterPerRouteConfigDestroyedOnMainThread) {
  const std::string filter_name = "per_route_config";
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  NiceMock<Server::MockOptions> options;
  ON_CALL(options, concurrency()).WillByDefault(testing::Return(1));
  ON_CALL(context, options()).WillByDefault(testing::ReturnRef(options));
  ScopedThreadLocalServerContextSetter setter(context);

  auto dynamic_module =
      newDynamicModule(testSharedObjectPath("http_integration_test", GetParam()), false);
  EXPECT_OK(dynamic_module);

  auto config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpPerRouteConfig(
          filter_name, "router config", std::move(dynamic_module.value()),
          context.mainThreadDispatcher());
  EXPECT_OK(config_or_status);
  auto config = std::move(config_or_status.value());

  Event::DispatcherThreadDeletableConstPtr deletable;
  EXPECT_CALL(context.dispatcher_, deleteInDispatcherThread(_))
      .WillOnce([&deletable](Event::DispatcherThreadDeletableConstPtr config_to_delete) {
        deletable = std::move(config_to_delete);
      });
  std::thread worker([&config]() { config.reset(); });
  worker.join();
  ASSERT_NE(nullptr, deletable);

  // Deleting the configuration invokes the module's destroy hook on the main thread and then
  // unloads the module.
  deletable.reset();
}

// The configuration bytes of the http_per_route_config_destroy_callback module, which calls the
// function pointer from its destroy hook.
struct PerRouteConfigDestroyRecorder {
  void (*on_destroy)(const void*) = [](const void* config) {
    static_cast<const PerRouteConfigDestroyRecorder*>(config)->destroy_threads->push_back(
        std::this_thread::get_id());
  };
  std::vector<std::thread::id>* destroy_threads;
};

// The server joins its workers after the main loop has exited, so the main dispatcher never runs
// again and only its shutdown can run the destroy hook of a configuration that a worker releases.
TEST(HttpFilter, PerRouteConfigReleasedOnAWorkerIsDestroyedAtShutdown) {
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr main_dispatcher = api->allocateDispatcher("main_thread");
  main_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
  auto dynamic_module =
      newDynamicModule(testSharedObjectPath("http_per_route_config_destroy_callback", "c"), false);
  ASSERT_OK(dynamic_module);

  std::vector<std::thread::id> destroy_threads;
  PerRouteConfigDestroyRecorder recorder{.destroy_threads = &destroy_threads};
  auto config_or_status = newDynamicModuleHttpPerRouteConfig(
      "filter", absl::string_view(reinterpret_cast<const char*>(&recorder), sizeof(recorder)),
      std::move(dynamic_module.value()), *main_dispatcher);
  ASSERT_OK(config_or_status);
  auto config = std::move(config_or_status.value());

  std::thread worker([&config]() { config.reset(); });
  worker.join();
  EXPECT_TRUE(destroy_threads.empty());
  main_dispatcher->shutdown();
  EXPECT_THAT(destroy_threads, ElementsAre(std::this_thread::get_id()));
}

// Records the thread of each teardown step of a configuration that has a callout in flight.
class DynamicModuleHttpFilterConfigReleaseTest : public testing::Test {
public:
  using TeardownSteps = std::vector<std::pair<std::string, std::thread::id>>;

  void SetUp() override {
    ON_CALL(context_, mainThreadDispatcher()).WillByDefault(testing::ReturnRef(*main_dispatcher_));
    ON_CALL(context_, clusterManager()).WillByDefault(testing::ReturnRef(cluster_manager_));
    ON_CALL(cluster_manager_, getThreadLocalCluster(_)).WillByDefault(testing::Return(&cluster_));
    EXPECT_CALL(cluster_.async_client_, send_(_, _, _)).WillOnce(testing::Return(&request_));
    EXPECT_CALL(request_, cancel()).WillOnce([this]() {
      teardown_steps_.emplace_back("cancel", std::this_thread::get_id());
    });

    auto config_or_status = makeNoOpConfig(context_, *stats_store_.rootScope());
    ASSERT_OK(config_or_status);
    config_ = std::move(config_or_status.value());
    config_->in_module_config_ = &teardown_steps_;
    config_->on_http_filter_config_destroy_ =
        [](envoy_dynamic_module_type_http_filter_config_module_ptr in_module_config) {
          static_cast<TeardownSteps*>(const_cast<void*>(in_module_config))
              ->emplace_back("destroy", std::this_thread::get_id());
        };

    uint64_t callout_id = 0;
    auto message = std::make_unique<Http::RequestMessageImpl>(
        Http::RequestHeaderMapPtr{new Http::TestRequestHeaderMapImpl{
            {":method", "GET"}, {":path", "/"}, {":authority", "host"}}});
    ASSERT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success,
              config_->sendHttpCallout(&callout_id, "cluster", std::move(message), 1000));
  }

  void releaseOnWorker() {
    std::thread worker([this]() { config_.reset(); });
    worker.join();
  }

  void expectTornDownOnThisThread() {
    EXPECT_THAT(teardown_steps_, ElementsAre(testing::Pair("destroy", std::this_thread::get_id()),
                                             testing::Pair("cancel", std::this_thread::get_id())));
  }

  TeardownSteps teardown_steps_;
  NiceMock<Upstream::MockClusterManager> cluster_manager_;
  NiceMock<Upstream::MockThreadLocalCluster> cluster_;
  NiceMock<Http::MockAsyncClientRequest> request_{&cluster_.async_client_};
  Stats::IsolatedStoreImpl stats_store_;
  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  // A configuration that the dispatcher still holds is destroyed with it, while the mocks that the
  // teardown calls are alive.
  Api::ApiPtr api_{Api::createApiForTest()};
  Event::DispatcherPtr main_dispatcher_{api_->allocateDispatcher("main_thread")};
  DynamicModuleHttpFilterConfigSharedPtr config_;
};

// A stream that outlives an ECDS update releases the replaced configuration on its worker, while
// the callouts of the configuration belong to the main thread.
TEST_F(DynamicModuleHttpFilterConfigReleaseTest, WorkerReleaseIsTornDownOnMainThread) {
  releaseOnWorker();
  EXPECT_TRUE(teardown_steps_.empty());
  main_dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  expectTornDownOnThisThread();
}

// The server joins its workers after the main loop has exited, so the main dispatcher never runs
// again and only its shutdown can tear the configuration down.
TEST_F(DynamicModuleHttpFilterConfigReleaseTest, WorkerReleaseIsTornDownAtShutdown) {
  releaseOnWorker();
  EXPECT_TRUE(teardown_steps_.empty());
  main_dispatcher_->shutdown();
  expectTornDownOnThisThread();
}

// The main thread tears the configuration down at once, without a turn of its event loop.
TEST_F(DynamicModuleHttpFilterConfigReleaseTest, MainThreadReleaseIsTornDownAtOnce) {
  config_.reset();
  expectTornDownOnThisThread();
}

TEST(HttpFilter, HeaderMapGetter) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter(nullptr, symbol_table, 0);

  EXPECT_EQ(std::nullopt, filter.requestHeaders());
  EXPECT_EQ(std::nullopt, filter.requestTrailers());
  EXPECT_EQ(std::nullopt, filter.responseHeaders());
  EXPECT_EQ(std::nullopt, filter.responseTrailers());

  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;
  filter.setDecoderFilterCallbacks(decoder_callbacks);
  filter.setEncoderFilterCallbacks(encoder_callbacks);

  EXPECT_CALL(decoder_callbacks, requestHeaders()).WillOnce(testing::Return(std::nullopt));
  EXPECT_CALL(decoder_callbacks, requestTrailers()).WillOnce(testing::Return(std::nullopt));
  EXPECT_CALL(encoder_callbacks, responseHeaders()).WillOnce(testing::Return(std::nullopt));
  EXPECT_CALL(encoder_callbacks, responseTrailers()).WillOnce(testing::Return(std::nullopt));

  EXPECT_EQ(std::nullopt, filter.requestHeaders());
  EXPECT_EQ(std::nullopt, filter.requestTrailers());
  EXPECT_EQ(std::nullopt, filter.responseHeaders());
  EXPECT_EQ(std::nullopt, filter.responseTrailers());

  TestRequestHeaderMapImpl request_headers{{}};
  TestResponseHeaderMapImpl response_headers{{}};
  TestRequestTrailerMapImpl request_trailers{{}};
  TestResponseTrailerMapImpl response_trailers{{}};
  EXPECT_CALL(decoder_callbacks, requestHeaders())
      .WillOnce(testing::Return(makeOptRef<Http::RequestHeaderMap>(request_headers)));
  EXPECT_CALL(decoder_callbacks, requestTrailers())
      .WillOnce(testing::Return(makeOptRef<Http::RequestTrailerMap>(request_trailers)));
  EXPECT_CALL(encoder_callbacks, responseHeaders())
      .WillOnce(testing::Return(makeOptRef<Http::ResponseHeaderMap>(response_headers)));
  EXPECT_CALL(encoder_callbacks, responseTrailers())
      .WillOnce(testing::Return(makeOptRef<Http::ResponseTrailerMap>(response_trailers)));
  EXPECT_EQ(request_headers, filter.requestHeaders().value());
  EXPECT_EQ(request_trailers, filter.requestTrailers().value());
  EXPECT_EQ(response_headers, filter.responseHeaders().value());
  EXPECT_EQ(response_trailers, filter.responseTrailers().value());
}

// TODO(wbpcode): use actual test programs for following tests.

// Test sendStreamData on invalid stream handle returns false.
TEST(HttpFilter, SendStreamDataOnInvalidStream) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter(nullptr, symbol_table, 0);

  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter.setDecoderFilterCallbacks(decoder_callbacks);

  // Try to send data on a non-existent stream (invalid handle).
  Buffer::OwnedImpl data("test");
  EXPECT_FALSE(filter.sendStreamData(0, data, false));
}

// Test resetHttpStream on invalid stream handle.
TEST(HttpFilter, ResetInvalidStream) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter(nullptr, symbol_table, 0);

  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter.setDecoderFilterCallbacks(decoder_callbacks);

  // Try to reset a non-existent stream (invalid handle).
  filter.resetHttpStream(0);
  // Should not crash - just no-op for invalid handle.
}

// Test sendStreamTrailers on invalid stream handle.
TEST(HttpFilter, SendStreamTrailersOnInvalidStream) {
  Stats::SymbolTableImpl symbol_table;
  DynamicModuleHttpFilter filter(nullptr, symbol_table, 0);

  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter.setDecoderFilterCallbacks(decoder_callbacks);

  // Try to send trailers on a non-existent stream (invalid handle).
  auto trailers = Http::RequestTrailerMapImpl::create();
  EXPECT_FALSE(filter.sendStreamTrailers(0, std::move(trailers)));
}

TEST(DynamicModuleHttpCalloutTest, CancelPendingRequest) {
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(dynamic_module);
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();

  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));

  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          "filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
          *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter->setDecoderFilterCallbacks(decoder_callbacks);

  // The module can start a callout from on_http_filter_new_, which runs before the in-module filter
  // is assigned, so the teardown guard below must not refuse it.
  NiceMock<Http::MockAsyncClientRequest> new_filter_req(&cluster->async_client_);
  EXPECT_CALL(cluster->async_client_, send_(_, _, _)).WillOnce(testing::Return(&new_filter_req));
  uint64_t new_filter_id = 0;
  auto new_filter_headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto new_filter_msg = std::make_unique<Http::RequestMessageImpl>(std::move(new_filter_headers));
  EXPECT_EQ(filter->sendHttpCallout(&new_filter_id, "cluster", std::move(new_filter_msg), 1000),
            envoy_dynamic_module_type_http_callout_init_result_Success);

  filter->initializeInModuleFilter();

  Http::AsyncClient::Callbacks* captured = nullptr;
  NiceMock<Http::MockAsyncClientRequest> req(&cluster->async_client_);
  EXPECT_CALL(cluster->async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        captured = &cb;
        return &req;
      });

  uint64_t id = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto msg = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  ASSERT_EQ(filter->sendHttpCallout(&id, "cluster", std::move(msg), 1000),
            envoy_dynamic_module_type_http_callout_init_result_Success);
  ASSERT_NE(captured, nullptr);

  // Cancel the callout when destroying the config. This should call cancel() on the async client
  // request.
  EXPECT_CALL(req, cancel());
  filter->onDestroy();

  // A callout started after the teardown is refused before it reaches the cluster, so it cannot
  // outlive the cancellation above.
  testing::Mock::VerifyAndClearExpectations(&cluster->async_client_);
  EXPECT_CALL(cluster->async_client_, send_(_, _, _)).Times(0);
  auto late_headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto late_msg = std::make_unique<Http::RequestMessageImpl>(std::move(late_headers));
  EXPECT_EQ(filter->sendHttpCallout(&id, "cluster", std::move(late_msg), 1000),
            envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest);
}

// A module starts a callout and a stream from its filter constructor and then fails to create the
// filter. Either teardown path, onDestroy() or the destructor alone, must release both.
static void expectFailedFilterCreationReleasesCallouts(bool call_on_destroy) {
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(dynamic_module);
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          "filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
          *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  // Declared before the filter, so they outlive it even when an assertion below returns early.
  NiceMock<Http::MockAsyncClientRequest> req(&cluster->async_client_);
  NiceMock<Http::MockAsyncClientStream> stream;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->setDecoderFilterCallbacks(decoder_callbacks);

  // The module starts a callout and a stream from its filter constructor and then fails to create
  // the filter, so initializeInModuleFilter() is skipped and the in-module filter stays null.
  EXPECT_CALL(cluster->async_client_, send_(_, _, _)).WillOnce(testing::Return(&req));
  uint64_t callout_id = 0;
  auto callout_headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  ASSERT_EQ(filter->sendHttpCallout(
                &callout_id, "cluster",
                std::make_unique<Http::RequestMessageImpl>(std::move(callout_headers)), 1000),
            envoy_dynamic_module_type_http_callout_init_result_Success);

  EXPECT_CALL(cluster->async_client_, start(_, _)).WillOnce(testing::Return(&stream));
  uint64_t stream_id = 0;
  auto stream_headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  ASSERT_EQ(filter->startHttpStream(
                &stream_id, "cluster",
                std::make_unique<Http::RequestMessageImpl>(std::move(stream_headers)), false, 1000),
            envoy_dynamic_module_type_http_callout_init_result_Success);

  // The filter is torn down after the 500. Its callout and stream must not outlive it, since the
  // async client keeps a reference to callbacks the filter owns.
  EXPECT_CALL(req, cancel());
  EXPECT_CALL(stream, reset());
  if (call_on_destroy) {
    // onDestroy() itself must release them, so check before the destructor runs, then expect
    // the destructor to release nothing a second time.
    filter->onDestroy();
    testing::Mock::VerifyAndClearExpectations(&req);
    testing::Mock::VerifyAndClearExpectations(&stream);
    EXPECT_CALL(req, cancel()).Times(0);
    EXPECT_CALL(stream, reset()).Times(0);
  }
  filter.reset();
  testing::Mock::VerifyAndClearExpectations(&req);
  testing::Mock::VerifyAndClearExpectations(&stream);
}

TEST(DynamicModuleHttpCalloutTest, FailedFilterCreationReleasesCalloutsOnDestroy) {
  expectFailedFilterCreationReleasesCallouts(/*call_on_destroy=*/true);
}

TEST(DynamicModuleHttpCalloutTest, FailedFilterCreationReleasesCalloutsInDestructor) {
  expectFailedFilterCreationReleasesCallouts(/*call_on_destroy=*/false);
}

TEST(DynamicModuleHttpStreamTest, HttpFilterHttpStreamCalloutOnComplete) {
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(dynamic_module);
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();

  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));

  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          "filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
          *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter->setDecoderFilterCallbacks(decoder_callbacks);

  // Mock AsyncClient
  NiceMock<Http::MockAsyncClientStream> stream;
  Http::AsyncClient::StreamCallbacks* captured_callbacks = nullptr;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& callbacks,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_callbacks = &callbacks;
        return &stream;
      });

  // Start Stream
  uint64_t stream_id;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto message = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  auto result = filter->startHttpStream(&stream_id, "cluster", std::move(message), false, 1000);
  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_Success);
  EXPECT_NE(captured_callbacks, nullptr);

  // Invoke onComplete
  if (captured_callbacks) {
    captured_callbacks->onComplete();
  }
}

TEST(DynamicModuleHttpStreamTest, StartHttpStreamDoesNotSetContentLength) {
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(dynamic_module);
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();

  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));

  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          "filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
          *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter->setDecoderFilterCallbacks(decoder_callbacks);

  // Mock AsyncClient
  NiceMock<Http::MockAsyncClientStream> stream;
  Http::AsyncClient::StreamCallbacks* captured_callbacks = nullptr;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& callbacks,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_callbacks = &callbacks;
        return &stream;
      });

  EXPECT_CALL(stream, sendHeaders(_, false)).WillOnce([](Http::RequestHeaderMap& headers, bool) {
    EXPECT_EQ(nullptr, headers.ContentLength());
  });
  EXPECT_CALL(stream, sendData(_, true));

  uint64_t stream_id = 0;
  char cluster_name[] = "cluster";
  char method_key[] = ":method";
  char method_value[] = "POST";
  char path_key[] = ":path";
  char path_value[] = "/";
  char authority_key[] = ":authority";
  char authority_value[] = "host";
  envoy_dynamic_module_type_module_http_header headers[] = {
      {method_key, strlen(method_key), method_value, strlen(method_value)},
      {path_key, strlen(path_key), path_value, strlen(path_value)},
      {authority_key, strlen(authority_key), authority_value, strlen(authority_value)}};
  char body[] = "hello";

  auto result = envoy_dynamic_module_callback_http_filter_start_http_stream(
      filter.get(), &stream_id, {cluster_name, strlen(cluster_name)}, headers, 3,
      {body, strlen(body)}, true, 1000);
  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_Success);
  EXPECT_NE(captured_callbacks, nullptr);
  EXPECT_NE(stream_id, 0);
  if (captured_callbacks != nullptr) {
    captured_callbacks->onComplete();
  }
}

TEST(DynamicModuleHttpStreamTest, StartHttpStreamAndNoCluster) {
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(dynamic_module);
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_)).WillRepeatedly(testing::Return(nullptr));

  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          "filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
          *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter->setDecoderFilterCallbacks(decoder_callbacks);

  uint64_t stream_id = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "POST"}, {":path", "/"}, {":authority", "host"}});
  auto message = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  message->body().add(absl::string_view("payload"));

  auto result = filter->startHttpStream(&stream_id, "cluster", std::move(message),
                                        true /* end_stream */, 1000);
  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_ClusterNotFound);
}

TEST(DynamicModuleHttpStreamTest, StartHttpStreamMissingRequiredHeaders) {
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(dynamic_module);
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();

  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));

  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          "filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
          *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter->setDecoderFilterCallbacks(decoder_callbacks);

  uint64_t stream_id;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{{":method", "POST"},
                                                                 {":authority", "host"}});
  auto message = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  message->body().add(absl::string_view("payload"));

  auto result = filter->startHttpStream(&stream_id, "cluster", std::move(message),
                                        true /* end_stream */, 1000);
  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders);
}

TEST(DynamicModuleHttpStreamTest, StartHttpStreamHandlesInlineResetDuringHeaders) {
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(dynamic_module);
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();

  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));

  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          "filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
          *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  filter->setDecoderFilterCallbacks(decoder_callbacks);

  // Mock AsyncClient
  NiceMock<Http::MockAsyncClientStream> stream;
  Http::AsyncClient::StreamCallbacks* captured_callbacks = nullptr;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& callbacks,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_callbacks = &callbacks;
        return &stream;
      });

  EXPECT_CALL(stream, sendHeaders(_, false)).WillOnce([&](Http::RequestHeaderMap&, bool) {
    ASSERT_NE(captured_callbacks, nullptr);
    captured_callbacks->onReset();
  });
  EXPECT_CALL(stream, sendData(_, _)).Times(0);

  uint64_t stream_id;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "POST"}, {":path", "/"}, {":authority", "host"}});
  auto message = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  message->body().add(absl::string_view("payload"));

  auto result = filter->startHttpStream(&stream_id, "cluster", std::move(message),
                                        true /* end_stream */, 1000);
  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest);
  EXPECT_NE(captured_callbacks, nullptr);
}

TEST(DynamicModuleHttpStreamTest, HttpFilterHttpStreamCalloutOnReset) {
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(dynamic_module);
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();

  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));

  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          "filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
          *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  // Mock AsyncClient
  NiceMock<Http::MockAsyncClientStream> stream;
  Http::AsyncClient::StreamCallbacks* captured_callbacks = nullptr;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .Times(5)
      .WillRepeatedly([&](Http::AsyncClient::StreamCallbacks& callbacks,
                          const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_callbacks = &callbacks;
        return &stream;
      });

  // The reset reaches the module from a posted callback, which does nothing once the filter is
  // destroyed or released. A reset by the module before then reaches it inline.
  filter_config_or_status.value()->on_http_filter_http_stream_reset_ = testHttpStreamReset;
  for (const absl::string_view action :
       {"none", "destroy", "release", "module_reset", "module_send"}) {
    test_hook_calls = 0;
    NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
    auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                            stats_scope->symbolTable(), 0);
    filter->initializeInModuleFilter();
    filter->setDecoderFilterCallbacks(decoder_callbacks);
    uint64_t stream_id;
    auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
        std::initializer_list<std::pair<std::string, std::string>>{
            {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
    auto message = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
    auto result = filter->startHttpStream(&stream_id, "cluster", std::move(message), false, 1000);
    EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_Success);
    EXPECT_NE(captured_callbacks, nullptr);

    Event::PostCb posted_cb;
    EXPECT_CALL(decoder_callbacks.dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
      posted_cb = std::move(cb);
    });
    captured_callbacks->onReset();
    ASSERT_NE(nullptr, posted_cb);
    const bool reported = action == "none" || action == "module_reset" || action == "module_send";
    std::weak_ptr<DynamicModuleHttpFilter> weak_filter = filter;
    if (action == "module_reset") {
      EXPECT_CALL(stream, reset()).Times(0);
      filter->resetHttpStream(stream_id);
      testing::Mock::VerifyAndClearExpectations(&stream);
    }
    if (action == "module_send") {
      // The sends succeed and drop their contents until the reset is reported.
      EXPECT_CALL(stream, sendData(_, _)).Times(0);
      EXPECT_CALL(stream, sendTrailers(_)).Times(0);
      Buffer::OwnedImpl data("data");
      EXPECT_TRUE(filter->sendStreamData(stream_id, data, false));
      EXPECT_TRUE(filter->sendStreamTrailers(stream_id,
                                             std::make_unique<Http::TestRequestTrailerMapImpl>()));
      testing::Mock::VerifyAndClearExpectations(&stream);
    }
    if (action == "destroy" || action == "release") {
      filter->onDestroy();
    }
    if (action == "release") {
      // The deferred destroy hook holds the filter until the deferred delete list is cleared.
      filter.reset();
      decoder_callbacks.dispatcher_.clearDeferredDeleteList();
      ASSERT_TRUE(weak_filter.expired());
    }
    EXPECT_EQ(action == "module_reset" ? 1 : 0, test_hook_calls) << action;
    posted_cb();
    EXPECT_EQ(reported ? 1 : 0, test_hook_calls) << action;
    if (reported) {
      EXPECT_EQ(stream_id, test_hook_last_id);
      EXPECT_EQ(envoy_dynamic_module_type_http_stream_reset_reason_LocalReset,
                test_hook_last_result);
    }
    if (action == "module_send") {
      // Once the reset is reported, the stream is gone.
      Buffer::OwnedImpl data("data");
      EXPECT_FALSE(filter->sendStreamData(stream_id, data, false));
    }
  }
}

// Test that a filter without decoder callbacks does not report stream resets, whether Envoy or the
// module resets the stream.
TEST(DynamicModuleHttpStreamTest, HttpFilterHttpStreamResetWithoutDecoderCallbacks) {
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(dynamic_module);
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");
  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));
  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          "filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
          *stats_scope, context);
  EXPECT_OK(filter_config_or_status);
  filter_config_or_status.value()->on_http_filter_http_stream_reset_ = testHttpStreamReset;

  NiceMock<Http::MockAsyncClientStream> stream;
  Http::AsyncClient::StreamCallbacks* captured_callbacks = nullptr;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .Times(2)
      .WillRepeatedly([&](Http::AsyncClient::StreamCallbacks& callbacks,
                          const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_callbacks = &callbacks;
        return &stream;
      });
  for (const bool reset_by_module : {false, true}) {
    test_hook_calls = 0;
    auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                            stats_scope->symbolTable(), 0);
    filter->initializeInModuleFilter();
    uint64_t stream_id;
    auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
        std::initializer_list<std::pair<std::string, std::string>>{
            {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
    ASSERT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success,
              filter->startHttpStream(
                  &stream_id, "cluster",
                  std::make_unique<Http::RequestMessageImpl>(std::move(headers)), false, 1000));
    if (reset_by_module) {
      EXPECT_CALL(stream, reset()).WillOnce([&]() { captured_callbacks->onReset(); });
      filter->resetHttpStream(stream_id);
      testing::Mock::VerifyAndClearExpectations(&stream);
    } else {
      captured_callbacks->onReset();
    }
    EXPECT_EQ(0, test_hook_calls) << reset_by_module;
    // The stream is gone, so a later reset by the module does nothing.
    filter->resetHttpStream(stream_id);
    EXPECT_EQ(0, test_hook_calls) << reset_by_module;
  }
}

TEST(DynamicModulesTest, HttpFilterResetHttpStream) {
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(dynamic_module);
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();

  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));

  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          "filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
          *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();

  NiceMock<Event::MockDispatcher> dispatcher;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  EXPECT_CALL(decoder_callbacks, dispatcher()).WillRepeatedly(testing::ReturnRef(dispatcher));
  filter->setDecoderFilterCallbacks(decoder_callbacks);

  // Mock AsyncClient
  NiceMock<Http::MockAsyncClientStream> stream;
  Http::AsyncClient::StreamCallbacks* captured_callbacks = nullptr;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& cb,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_callbacks = &cb;
        return &stream;
      });

  // Start Stream
  uint64_t stream_id;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto message = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  auto result = filter->startHttpStream(&stream_id, "cluster", std::move(message), false, 1000);
  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_Success);

  // Expect reset to be called on the stream - once by resetHttpStream and possibly again by
  // onDestroy cleanup.
  EXPECT_CALL(stream, reset()).WillOnce([&]() {
    // Simulate stream being reset and cleaned up. The async client stream may call onReset callback
    // inline during reset, so we need to make sure to handle that correctly.
    captured_callbacks->onReset();
  });
  // The module hears about a reset that it requested before its call returns.
  filter_config_or_status.value()->on_http_filter_http_stream_reset_ = testHttpStreamReset;
  test_hook_calls = 0;
  EXPECT_CALL(dispatcher, post(_)).Times(0);
  filter->resetHttpStream(stream_id);
  EXPECT_EQ(1, test_hook_calls);
  testing::Mock::VerifyAndClearExpectations(&dispatcher);

  // Resetting a non-existent stream should not crash.
  filter->resetHttpStream(99999);

  // Clean up properly.
  filter->onDestroy();

  // A stream started after the teardown is refused before it reaches the cluster, so it cannot
  // outlive the reset above.
  testing::Mock::VerifyAndClearExpectations(&cluster->async_client_);
  EXPECT_CALL(cluster->async_client_, start(_, _)).Times(0);
  auto late_headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto late_message = std::make_unique<Http::RequestMessageImpl>(std::move(late_headers));
  EXPECT_EQ(filter->startHttpStream(&stream_id, "cluster", std::move(late_message), false, 1000),
            envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest);
}

TEST(DynamicModulesTest, HttpFilterStartHttpStreamNoBodyEndStream) {
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(dynamic_module);
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();

  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));

  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          "filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
          *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();

  NiceMock<Event::MockDispatcher> dispatcher;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  EXPECT_CALL(decoder_callbacks, dispatcher()).WillRepeatedly(testing::ReturnRef(dispatcher));
  filter->setDecoderFilterCallbacks(decoder_callbacks);

  // Mock AsyncClient
  NiceMock<Http::MockAsyncClientStream> stream;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks&,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        return &stream;
      });

  // Expect sendHeaders with end_stream=true (no body, so headers end the stream).
  EXPECT_CALL(stream, sendHeaders(_, true));

  // Start Stream with end_stream=true and no body.
  uint64_t stream_id;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto message = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  // No body added to the message.
  auto result = filter->startHttpStream(&stream_id, "cluster", std::move(message), true, 1000);
  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_Success);

  // Clean up properly.
  filter->onDestroy();
}

TEST(DynamicModulesTest, HttpFilterStartHttpStreamInlineResetOnHeaders) {
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(dynamic_module);
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();

  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));

  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          "filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
          *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();

  NiceMock<Event::MockDispatcher> dispatcher;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  EXPECT_CALL(decoder_callbacks, dispatcher()).WillRepeatedly(testing::ReturnRef(dispatcher));
  filter->setDecoderFilterCallbacks(decoder_callbacks);

  // Mock AsyncClient - will reset inline when sendHeaders is called.
  NiceMock<Http::MockAsyncClientStream> stream;
  Http::AsyncClient::StreamCallbacks* captured_callbacks = nullptr;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& callbacks,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_callbacks = &callbacks;
        return &stream;
      });

  // When sendHeaders is called with end_stream=true, simulate an inline reset.
  EXPECT_CALL(stream, sendHeaders(_, true)).WillOnce([&](Http::RequestHeaderMap&, bool) {
    // Simulate stream resetting inline.
    captured_callbacks->onReset();
  });

  // Start Stream with no body and end_stream=true.
  uint64_t stream_id;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto message = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  auto result = filter->startHttpStream(&stream_id, "cluster", std::move(message), true, 1000);
  // Should still return success even with inline reset.
  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest);

  // Clean up properly.
  filter->onDestroy();
}

TEST(DynamicModulesTest, HttpFilterStartHttpStreamInlineResetOnData) {
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(dynamic_module);
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();

  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));

  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          "filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
          *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();

  NiceMock<Event::MockDispatcher> dispatcher;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  EXPECT_CALL(decoder_callbacks, dispatcher()).WillRepeatedly(testing::ReturnRef(dispatcher));
  filter->setDecoderFilterCallbacks(decoder_callbacks);

  // Mock AsyncClient - will reset inline when sendData is called.
  NiceMock<Http::MockAsyncClientStream> stream;
  Http::AsyncClient::StreamCallbacks* captured_callbacks = nullptr;
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& callbacks,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        captured_callbacks = &callbacks;
        return &stream;
      });

  // sendHeaders succeeds.
  EXPECT_CALL(stream, sendHeaders(_, false));
  // When sendData is called, simulate an inline reset.
  EXPECT_CALL(stream, sendData(_, true)).WillOnce([&](Buffer::Instance&, bool) {
    // Simulate stream resetting inline.
    captured_callbacks->onReset();
  });

  // Start Stream with body and end_stream=true.
  uint64_t stream_id;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "POST"}, {":path", "/"}, {":authority", "host"}});
  auto message = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  message->body().add("request body");
  auto result = filter->startHttpStream(&stream_id, "cluster", std::move(message), true, 1000);
  // Should still return success even with inline reset on data.
  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest);

  // Clean up properly.
  filter->onDestroy();
}

// Test that startHttpStream returns CannotCreateRequest when async_client.start() returns nullptr.
TEST(DynamicModulesTest, StartHttpStreamCannotCreateRequest) {
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(dynamic_module);
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");

  Upstream::MockClusterManager cluster_manager;
  auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();

  EXPECT_CALL(cluster_manager, getThreadLocalCluster(_))
      .WillRepeatedly(testing::Return(cluster.get()));

  EXPECT_CALL(context, clusterManager()).WillRepeatedly(testing::ReturnRef(cluster_manager));

  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          "filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
          *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  NiceMock<Event::MockDispatcher> dispatcher;
  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  EXPECT_CALL(decoder_callbacks, dispatcher()).WillRepeatedly(testing::ReturnRef(dispatcher));
  filter->setDecoderFilterCallbacks(decoder_callbacks);

  // Mock AsyncClient to return nullptr when start() is called.
  EXPECT_CALL(cluster->async_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks&,
                    const Http::AsyncClient::StreamOptions&) -> Http::AsyncClient::Stream* {
        return nullptr;
      });

  uint64_t stream_id = 0;
  auto headers = std::make_unique<Http::TestRequestHeaderMapImpl>(
      std::initializer_list<std::pair<std::string, std::string>>{
          {":method", "GET"}, {":path", "/"}, {":authority", "host"}});
  auto message = std::make_unique<Http::RequestMessageImpl>(std::move(headers));
  auto result = filter->startHttpStream(&stream_id, "cluster", std::move(message), false, 1000);
  EXPECT_EQ(result, envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest);

  // Stream ID should not be set on failure.
  EXPECT_EQ(stream_id, 0);

  // Clean up.
  filter->onDestroy();
}

// Verifies that the decode and encode continue states are tracked independently, so a request
// body that returns Continue leaves a response held at encodeHeaders resumable via
// continueEncoding(). A single shared flag used to suppress this resume.
TEST(DynamicModulesTest, PerDirectionContinueDecodeDoesNotBlockEncode) {
  ScopedTestHookStatuses reset_statuses;
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(dynamic_module);
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          "filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
          *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;
  filter->setDecoderFilterCallbacks(decoder_callbacks);
  filter->setEncoderFilterCallbacks(encoder_callbacks);

  // The encode direction is stopped, so it must stay resumable. A repeat continueDecoding() stays
  // a no-op because the decode direction is continued.
  EXPECT_CALL(decoder_callbacks, continueDecoding()).Times(0);
  EXPECT_CALL(encoder_callbacks, continueEncoding());

  // The module holds the response at encodeHeaders.
  filter_config_or_status.value()->on_http_filter_response_headers_ = testResponseHeaders;
  test_response_headers_status =
      envoy_dynamic_module_type_on_http_filter_response_headers_status_StopIteration;
  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->encodeHeaders(response_headers, false));

  // A request body chunk returns Continue, which a single shared flag would also have read as a
  // continue of the response.
  Buffer::OwnedImpl data;
  EXPECT_EQ(FilterDataStatus::Continue, filter->decodeData(data, false));

  filter->continueDecoding();
  filter->continueEncoding();

  filter->onDestroy();
}

// The symmetric case. A response body that returns Continue leaves a request held at decodeHeaders
// resumable via continueDecoding().
TEST(DynamicModulesTest, PerDirectionContinueEncodeDoesNotBlockDecode) {
  ScopedTestHookStatuses reset_statuses;
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(dynamic_module);
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto stats_scope = stats_store.createScope("");
  auto filter_config_or_status =
      Envoy::Extensions::DynamicModules::HttpFilters::newDynamicModuleHttpFilterConfig(
          "filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
          *stats_scope, context);
  EXPECT_OK(filter_config_or_status);

  auto filter = std::make_shared<DynamicModuleHttpFilter>(filter_config_or_status.value(),
                                                          stats_scope->symbolTable(), 0);
  filter->initializeInModuleFilter();
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;
  filter->setDecoderFilterCallbacks(decoder_callbacks);
  filter->setEncoderFilterCallbacks(encoder_callbacks);

  // The decode direction is stopped, so it must stay resumable. A repeat continueEncoding() stays
  // a no-op because the encode direction is continued.
  EXPECT_CALL(encoder_callbacks, continueEncoding()).Times(0);
  EXPECT_CALL(decoder_callbacks, continueDecoding());

  // The module holds the request at decodeHeaders.
  filter_config_or_status.value()->on_http_filter_request_headers_ = testRequestHeaders;
  test_request_headers_status =
      envoy_dynamic_module_type_on_http_filter_request_headers_status_StopIteration;
  TestRequestHeaderMapImpl request_headers{{":path", "/"}};
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->decodeHeaders(request_headers, false));

  // A response body chunk returns Continue, which a single shared flag would also have read as a
  // continue of the request.
  Buffer::OwnedImpl data;
  EXPECT_EQ(FilterDataStatus::Continue, filter->encodeData(data, false));

  filter->continueEncoding();
  filter->continueDecoding();

  filter->onDestroy();
}

// The filter manager delivers a metadata frame to a filter whose headers returned StopIteration,
// and the filter passes the frame on without resuming the stream. Each test builds the filter from
// the no_op module, whose headers hooks a test can replace to stop a direction.
class DynamicModuleHttpFilterMetadataTest : public testing::Test {
public:
  void SetUp() override {
    auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
    ASSERT_OK(dynamic_module);
    auto filter_config_or_status = newDynamicModuleHttpFilterConfig(
        "filter", "", DefaultMetricsNamespace, false, std::move(dynamic_module.value()),
        *stats_scope_, context_);
    ASSERT_OK(filter_config_or_status);
    filter_config_ = filter_config_or_status.value();
  }

  // Makes the module stop both directions at their headers, as a module that waits for an
  // asynchronous result before it continues does.
  void stopAtHeaders() {
    filter_config_->on_http_filter_request_headers_ =
        +[](envoy_dynamic_module_type_http_filter_envoy_ptr,
            envoy_dynamic_module_type_http_filter_module_ptr, bool) {
          return envoy_dynamic_module_type_on_http_filter_request_headers_status_StopIteration;
        };
    filter_config_->on_http_filter_response_headers_ =
        +[](envoy_dynamic_module_type_http_filter_envoy_ptr,
            envoy_dynamic_module_type_http_filter_module_ptr, bool) {
          return envoy_dynamic_module_type_on_http_filter_response_headers_status_StopIteration;
        };
  }

  DynamicModuleHttpFilterSharedPtr newFilter() {
    auto filter =
        std::make_shared<DynamicModuleHttpFilter>(filter_config_, stats_scope_->symbolTable(), 0);
    filter->initializeInModuleFilter();
    filter->setDecoderFilterCallbacks(decoder_callbacks_);
    filter->setEncoderFilterCallbacks(encoder_callbacks_);
    return filter;
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  Stats::IsolatedStoreImpl stats_store_;
  Stats::ScopeSharedPtr stats_scope_{stats_store_.createScope("")};
  DynamicModuleHttpFilterConfigSharedPtr filter_config_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  MetadataMap metadata_{{"key", "value"}};
};

// A request metadata frame after the module stopped at the request headers used to mark the decode
// direction as continued, so the module's continueDecoding() was dropped and the request hung.
TEST_F(DynamicModuleHttpFilterMetadataTest, DecodeMetadataKeepsStoppedRequestResumable) {
  stopAtHeaders();
  auto filter = newFilter();
  TestRequestHeaderMapImpl headers{{":path", "/"}};
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->decodeHeaders(headers, false));

  // Passing the metadata on resumes neither direction, and nothing here touches the response.
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  EXPECT_CALL(encoder_callbacks_, continueEncoding()).Times(0);
  EXPECT_EQ(FilterMetadataStatus::Continue, filter->decodeMetadata(metadata_));
  testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);

  // The module's continue resumes the request once, and a repeat stays a no-op.
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  filter->continueDecoding();
  filter->continueDecoding();

  filter->onDestroy();
}

// A response metadata frame after the module stopped at the response headers used to mark the
// encode direction as continued, so the module's continueEncoding() was dropped and the response
// hung.
TEST_F(DynamicModuleHttpFilterMetadataTest, EncodeMetadataKeepsStoppedResponseResumable) {
  stopAtHeaders();
  auto filter = newFilter();
  TestResponseHeaderMapImpl headers{{":status", "200"}};
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->encodeHeaders(headers, false));

  // Passing the metadata on resumes neither direction, and nothing here touches the request.
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  EXPECT_CALL(encoder_callbacks_, continueEncoding()).Times(0);
  EXPECT_EQ(FilterMetadataStatus::Continue, filter->encodeMetadata(metadata_));
  testing::Mock::VerifyAndClearExpectations(&encoder_callbacks_);

  // The module's continue resumes the response once, and a repeat stays a no-op.
  EXPECT_CALL(encoder_callbacks_, continueEncoding());
  filter->continueEncoding();
  filter->continueEncoding();

  filter->onDestroy();
}

// Request metadata that arrives while the module holds the response leaves the response
// resumable, so a metadata hook never changes the other direction's state.
TEST_F(DynamicModuleHttpFilterMetadataTest, DecodeMetadataKeepsStoppedResponseResumable) {
  stopAtHeaders();
  auto filter = newFilter();
  TestRequestHeaderMapImpl request_headers{{":path", "/"}};
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->decodeHeaders(request_headers, false));
  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->encodeHeaders(response_headers, false));

  EXPECT_CALL(encoder_callbacks_, continueEncoding()).Times(0);
  EXPECT_EQ(FilterMetadataStatus::Continue, filter->decodeMetadata(metadata_));
  testing::Mock::VerifyAndClearExpectations(&encoder_callbacks_);

  EXPECT_CALL(encoder_callbacks_, continueEncoding());
  filter->continueEncoding();

  filter->onDestroy();
}

// The mirror case. Response metadata that arrives while the module holds the request leaves the
// request resumable.
TEST_F(DynamicModuleHttpFilterMetadataTest, EncodeMetadataKeepsStoppedRequestResumable) {
  stopAtHeaders();
  auto filter = newFilter();
  TestRequestHeaderMapImpl request_headers{{":path", "/"}};
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->decodeHeaders(request_headers, false));
  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter->encodeHeaders(response_headers, false));

  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  EXPECT_EQ(FilterMetadataStatus::Continue, filter->encodeMetadata(metadata_));
  testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);

  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  filter->continueDecoding();

  filter->onDestroy();
}

// After headers that returned Continue, a metadata frame keeps both directions continued, so the
// module's continue calls stay no-ops on directions that are already iterating.
TEST_F(DynamicModuleHttpFilterMetadataTest, MetadataKeepsContinuedStreamContinued) {
  auto filter = newFilter();
  TestRequestHeaderMapImpl request_headers{{":path", "/"}};
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->decodeHeaders(request_headers, false));
  EXPECT_EQ(FilterMetadataStatus::Continue, filter->decodeMetadata(metadata_));
  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_EQ(FilterHeadersStatus::Continue, filter->encodeHeaders(response_headers, false));
  EXPECT_EQ(FilterMetadataStatus::Continue, filter->encodeMetadata(metadata_));

  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  EXPECT_CALL(encoder_callbacks_, continueEncoding()).Times(0);
  filter->continueDecoding();
  filter->continueEncoding();

  filter->onDestroy();
}

// Drives the continue state through test hooks that return the statuses each test sets. The mock
// callbacks stand in for the filter manager, whose continue can replay a buffered body into the
// filter before it returns.
class DynamicModuleHttpFilterContinueTest : public testing::Test {
public:
  void SetUp() override {
    resetTestHookStatuses();
    auto config_or = makeNoOpConfig(context_, *stats_scope_);
    ASSERT_OK(config_or);
    config_ = config_or.value();
    auto& config = config_;
    config->on_http_filter_request_headers_ = testRequestHeaders;
    config->on_http_filter_request_body_ = testRequestBody;
    config->on_http_filter_request_trailers_ = testRequestTrailers;
    config->on_http_filter_response_headers_ = testResponseHeaders;
    config->on_http_filter_response_body_ = testResponseBody;
    config->on_http_filter_response_trailers_ = testResponseTrailers;

    filter_ = std::make_shared<DynamicModuleHttpFilter>(config, stats_scope_->symbolTable(), 0);
    filter_->initializeInModuleFilter();
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
  }

  void TearDown() override {
    if (filter_ != nullptr) {
      filter_->onDestroy();
    }
    resetTestHookStatuses();
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  Stats::IsolatedStoreImpl stats_store_;
  Stats::ScopeSharedPtr stats_scope_ = stats_store_.createScope("");
  DynamicModuleHttpFilterConfigSharedPtr config_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  std::shared_ptr<DynamicModuleHttpFilter> filter_;
  TestRequestHeaderMapImpl request_headers_{{":path", "/"}};
  TestResponseHeaderMapImpl response_headers_{{":status", "200"}};
  TestRequestTrailerMapImpl request_trailers_{{"trailer", "value"}};
  TestResponseTrailerMapImpl response_trailers_{{"trailer", "value"}};
};

// A continue before the response headers reach the filter must not reach the filter manager, which
// would resume response headers that do not exist yet.
TEST_F(DynamicModuleHttpFilterContinueTest, ContinueEncodingBeforeEncodeHeadersIsDropped) {
  EXPECT_CALL(encoder_callbacks_, continueEncoding()).Times(0);
  EXPECT_LOG_CONTAINS("debug",
                      "continue_encoding ignored, the response is iterating, filter_name=filter",
                      filter_->continueEncoding());
  testing::Mock::VerifyAndClearExpectations(&encoder_callbacks_);

  // Once a hook stops the direction, the module can resume it.
  test_response_headers_status =
      envoy_dynamic_module_type_on_http_filter_response_headers_status_StopIteration;
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter_->encodeHeaders(response_headers_, false));
  EXPECT_CALL(encoder_callbacks_, continueEncoding());
  EXPECT_LOG_NOT_CONTAINS("debug", "continue_encoding ignored", filter_->continueEncoding());
}

// The same for the request. A continue before the filter's request headers hook has run must not
// resume the request past an earlier filter that still holds it.
TEST_F(DynamicModuleHttpFilterContinueTest, ContinueDecodingBeforeDecodeHeadersIsDropped) {
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  EXPECT_LOG_CONTAINS("debug",
                      "continue_decoding ignored, the request is iterating, filter_name=filter",
                      filter_->continueDecoding());
  testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);

  test_request_headers_status =
      envoy_dynamic_module_type_on_http_filter_request_headers_status_StopIteration;
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter_->decodeHeaders(request_headers_, false));
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  EXPECT_LOG_NOT_CONTAINS("debug", "continue_decoding ignored", filter_->continueDecoding());
}

// A continue from inside the headers hook that then stops arrives while the direction is still
// iterating, so it is ignored, and the same call from outside the hook resumes the stream.
TEST_F(DynamicModuleHttpFilterContinueTest, ContinueFromInsideAHookThatStopsIsIgnored) {
  config_->on_http_filter_request_headers_ = testRequestHeadersContinueThenStop;
  config_->on_http_filter_response_headers_ = testResponseHeadersContinueThenStop;
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  EXPECT_CALL(encoder_callbacks_, continueEncoding()).Times(0);
  EXPECT_LOG_CONTAINS("debug", "continue_decoding ignored",
                      EXPECT_EQ(FilterHeadersStatus::StopIteration,
                                filter_->decodeHeaders(request_headers_, false)));
  EXPECT_LOG_CONTAINS("debug", "continue_encoding ignored",
                      EXPECT_EQ(FilterHeadersStatus::StopIteration,
                                filter_->encodeHeaders(response_headers_, false)));
  testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);
  testing::Mock::VerifyAndClearExpectations(&encoder_callbacks_);

  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  EXPECT_CALL(encoder_callbacks_, continueEncoding());
  filter_->continueDecoding();
  filter_->continueEncoding();
}

// After a ``StopAllIterationAndBuffer`` from the headers hook, the filter manager replays the
// buffered body into the filter from inside continueDecoding(). A body hook that stops again keeps
// its stop, so the module's next continue still resumes the request.
TEST_F(DynamicModuleHttpFilterContinueTest, ReplayedRequestBodyThatStopsKeepsItsStop) {
  Buffer::OwnedImpl body("body");
  EXPECT_CALL(decoder_callbacks_, continueDecoding())
      .WillOnce([&]() {
        EXPECT_EQ(FilterDataStatus::StopIterationAndBuffer, filter_->decodeData(body, true));
      })
      .WillOnce(testing::Return());

  test_request_headers_status =
      envoy_dynamic_module_type_on_http_filter_request_headers_status_StopAllIterationAndBuffer;
  EXPECT_EQ(FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(request_headers_, false));

  test_request_body_status =
      envoy_dynamic_module_type_on_http_filter_request_body_status_StopIterationAndBuffer;
  filter_->continueDecoding();
  filter_->continueDecoding();
}

// The same for the response.
TEST_F(DynamicModuleHttpFilterContinueTest, ReplayedResponseBodyThatStopsKeepsItsStop) {
  Buffer::OwnedImpl body("body");
  EXPECT_CALL(encoder_callbacks_, continueEncoding())
      .WillOnce([&]() {
        EXPECT_EQ(FilterDataStatus::StopIterationAndBuffer, filter_->encodeData(body, true));
      })
      .WillOnce(testing::Return());

  test_response_headers_status =
      envoy_dynamic_module_type_on_http_filter_response_headers_status_StopAllIterationAndBuffer;
  EXPECT_EQ(FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->encodeHeaders(response_headers_, false));

  test_response_body_status =
      envoy_dynamic_module_type_on_http_filter_response_body_status_StopIterationAndBuffer;
  filter_->continueEncoding();
  filter_->continueEncoding();
}

// The replay carries the buffered trailers too. A trailers hook that stops again keeps its stop, so
// the module's next continue still resumes the request.
TEST_F(DynamicModuleHttpFilterContinueTest, ReplayedRequestTrailersThatStopKeepTheirStop) {
  Buffer::OwnedImpl body("body");
  EXPECT_CALL(decoder_callbacks_, continueDecoding())
      .WillOnce([&]() {
        EXPECT_EQ(FilterDataStatus::Continue, filter_->decodeData(body, false));
        EXPECT_EQ(FilterTrailersStatus::StopIteration, filter_->decodeTrailers(request_trailers_));
      })
      .WillOnce(testing::Return());

  test_request_headers_status =
      envoy_dynamic_module_type_on_http_filter_request_headers_status_StopAllIterationAndBuffer;
  EXPECT_EQ(FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(request_headers_, false));

  test_request_trailers_status =
      envoy_dynamic_module_type_on_http_filter_request_trailers_status_StopIteration;
  filter_->continueDecoding();
  filter_->continueDecoding();
}

// The same for the response trailers.
TEST_F(DynamicModuleHttpFilterContinueTest, ReplayedResponseTrailersThatStopKeepTheirStop) {
  Buffer::OwnedImpl body("body");
  EXPECT_CALL(encoder_callbacks_, continueEncoding())
      .WillOnce([&]() {
        EXPECT_EQ(FilterDataStatus::Continue, filter_->encodeData(body, false));
        EXPECT_EQ(FilterTrailersStatus::StopIteration, filter_->encodeTrailers(response_trailers_));
      })
      .WillOnce(testing::Return());

  test_response_headers_status =
      envoy_dynamic_module_type_on_http_filter_response_headers_status_StopAllIterationAndBuffer;
  EXPECT_EQ(FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->encodeHeaders(response_headers_, false));

  test_response_trailers_status =
      envoy_dynamic_module_type_on_http_filter_response_trailers_status_StopIteration;
  filter_->continueEncoding();
  filter_->continueEncoding();
}

// A 1xx response never changes the filter's iteration state, so the 1xx hook leaves a stopped
// response resumable. The filter manager sends 1xx headers before the final ones, so this order
// only pins that the 1xx hook does not write the flag.
TEST_F(DynamicModuleHttpFilterContinueTest, Encode1xxHeadersLeavesAStopAlone) {
  EXPECT_CALL(encoder_callbacks_, continueEncoding());
  test_response_headers_status =
      envoy_dynamic_module_type_on_http_filter_response_headers_status_StopIteration;
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter_->encodeHeaders(response_headers_, false));
  TestResponseHeaderMapImpl continue_headers{{":status", "100"}};
  EXPECT_EQ(Filter1xxHeadersStatus::Continue, filter_->encode1xxHeaders(continue_headers));
  filter_->continueEncoding();
}

// The filter manager keeps iterating after ``ContinueAndDontEndStream``, so a later continue from
// the module would be a repeat continue.
TEST_F(DynamicModuleHttpFilterContinueTest, ContinueAndDontEndStreamCountsAsContinued) {
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  EXPECT_CALL(encoder_callbacks_, continueEncoding()).Times(0);

  test_request_headers_status =
      envoy_dynamic_module_type_on_http_filter_request_headers_status_ContinueAndDontEndStream;
  EXPECT_EQ(FilterHeadersStatus::ContinueAndDontEndStream,
            filter_->decodeHeaders(request_headers_, true));
  test_response_headers_status =
      envoy_dynamic_module_type_on_http_filter_response_headers_status_ContinueAndDontEndStream;
  EXPECT_EQ(FilterHeadersStatus::ContinueAndDontEndStream,
            filter_->encodeHeaders(response_headers_, true));

  filter_->continueDecoding();
  filter_->continueEncoding();
}

// A body hook that returns Continue resumes a filter that stopped on headers, so the filter manager
// is iterating again and a later continue from the module would be a repeat continue.
TEST_F(DynamicModuleHttpFilterContinueTest, RequestBodyContinueAfterAStopIsAContinue) {
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  test_request_headers_status =
      envoy_dynamic_module_type_on_http_filter_request_headers_status_StopIteration;
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter_->decodeHeaders(request_headers_, false));
  Buffer::OwnedImpl body("body");
  EXPECT_EQ(FilterDataStatus::Continue, filter_->decodeData(body, true));
  filter_->continueDecoding();
}

// The same for the response.
TEST_F(DynamicModuleHttpFilterContinueTest, ResponseBodyContinueAfterAStopIsAContinue) {
  EXPECT_CALL(encoder_callbacks_, continueEncoding()).Times(0);
  test_response_headers_status =
      envoy_dynamic_module_type_on_http_filter_response_headers_status_StopIteration;
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter_->encodeHeaders(response_headers_, false));
  Buffer::OwnedImpl body("body");
  EXPECT_EQ(FilterDataStatus::Continue, filter_->encodeData(body, true));
  filter_->continueEncoding();
}

// A trailers hook that stops holds the request, so the module's continue must reach the filter
// manager.
TEST_F(DynamicModuleHttpFilterContinueTest, RequestTrailersStopIsAStop) {
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  EXPECT_EQ(FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  test_request_trailers_status =
      envoy_dynamic_module_type_on_http_filter_request_trailers_status_StopIteration;
  EXPECT_EQ(FilterTrailersStatus::StopIteration, filter_->decodeTrailers(request_trailers_));
  filter_->continueDecoding();
}

// A trailers hook that returns Continue resumes a filter that stopped on headers, so a later
// continue from the module would be a repeat continue.
TEST_F(DynamicModuleHttpFilterContinueTest, RequestTrailersContinueAfterAStopIsAContinue) {
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  test_request_headers_status =
      envoy_dynamic_module_type_on_http_filter_request_headers_status_StopIteration;
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  filter_->continueDecoding();
}

// The same two cases for the response trailers.
TEST_F(DynamicModuleHttpFilterContinueTest, ResponseTrailersStopIsAStop) {
  EXPECT_CALL(encoder_callbacks_, continueEncoding());
  EXPECT_EQ(FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  test_response_trailers_status =
      envoy_dynamic_module_type_on_http_filter_response_trailers_status_StopIteration;
  EXPECT_EQ(FilterTrailersStatus::StopIteration, filter_->encodeTrailers(response_trailers_));
  filter_->continueEncoding();
}

TEST_F(DynamicModuleHttpFilterContinueTest, ResponseTrailersContinueAfterAStopIsAContinue) {
  EXPECT_CALL(encoder_callbacks_, continueEncoding()).Times(0);
  test_response_headers_status =
      envoy_dynamic_module_type_on_http_filter_response_headers_status_StopIteration;
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter_->encodeHeaders(response_headers_, false));
  EXPECT_EQ(FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));
  filter_->continueEncoding();
}

// The module's own continue marks its direction continued, so a second continue before the next
// stop is ignored rather than repeated.
TEST_F(DynamicModuleHttpFilterContinueTest, SecondContinueAfterAStopIsIgnored) {
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  EXPECT_CALL(encoder_callbacks_, continueEncoding());
  test_request_headers_status =
      envoy_dynamic_module_type_on_http_filter_request_headers_status_StopIteration;
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter_->decodeHeaders(request_headers_, false));
  test_response_headers_status =
      envoy_dynamic_module_type_on_http_filter_response_headers_status_StopIteration;
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter_->encodeHeaders(response_headers_, false));

  filter_->continueDecoding();
  filter_->continueDecoding();
  filter_->continueEncoding();
  filter_->continueEncoding();
}

// The response of the module's own local reply passes the filter without calling the module, so a
// response headers hook that would stop never runs.
TEST_F(DynamicModuleHttpFilterContinueTest, ResponseHeadersAfterALocalReplySkipTheModule) {
  test_response_headers_status =
      envoy_dynamic_module_type_on_http_filter_response_headers_status_StopIteration;
  filter_->sendLocalReply(Code::Forbidden, "", nullptr, std::nullopt, "denied");
  EXPECT_EQ(FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
}

// After a module that stopped on the response headers sends its own response body or trailers,
// those pass the filter as Continue without calling the module. That resumes the filter, so a later
// continue from the module would be a repeat continue.
TEST_F(DynamicModuleHttpFilterContinueTest, ResponseDataAfterALocalResponseIsAContinue) {
  EXPECT_CALL(encoder_callbacks_, continueEncoding()).Times(0);
  test_response_headers_status =
      envoy_dynamic_module_type_on_http_filter_response_headers_status_StopIteration;
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter_->encodeHeaders(response_headers_, false));
  // A module call in place of the early return would answer with this stop.
  test_response_body_status =
      envoy_dynamic_module_type_on_http_filter_response_body_status_StopIterationNoBuffer;
  Buffer::OwnedImpl body("body");
  filter_->sendResponseData(body, false);
  EXPECT_EQ(FilterDataStatus::Continue, filter_->encodeData(body, false));
  filter_->continueEncoding();
}

TEST_F(DynamicModuleHttpFilterContinueTest, ResponseTrailersAfterALocalResponseIsAContinue) {
  EXPECT_CALL(encoder_callbacks_, continueEncoding()).Times(0);
  test_response_headers_status =
      envoy_dynamic_module_type_on_http_filter_response_headers_status_StopIteration;
  EXPECT_EQ(FilterHeadersStatus::StopIteration, filter_->encodeHeaders(response_headers_, false));
  test_response_trailers_status =
      envoy_dynamic_module_type_on_http_filter_response_trailers_status_StopIteration;
  filter_->sendResponseTrailers(Http::ResponseTrailerMapImpl::create());
  EXPECT_EQ(FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));
  filter_->continueEncoding();
}

namespace {

// What the injecting test hooks below got back from the inject callbacks.
bool g_inject_request_result = true;
bool g_inject_response_result = true;

// The hooks inject data without the end, so only the checks a hook can trip drop them, and the
// scheduled event injects the end of each stream.
void injectBothDirections(envoy_dynamic_module_type_http_filter_envoy_ptr filter_ptr,
                          bool end_stream = false) {
  g_inject_request_result = envoy_dynamic_module_callback_http_inject_request_data(
      filter_ptr, {"request", 7}, end_stream);
  g_inject_response_result = envoy_dynamic_module_callback_http_inject_response_data(
      filter_ptr, {"response", 8}, end_stream);
}

envoy_dynamic_module_type_on_http_filter_request_headers_status
injectingRequestHeaders(envoy_dynamic_module_type_http_filter_envoy_ptr filter_ptr,
                        envoy_dynamic_module_type_http_filter_module_ptr, bool) {
  injectBothDirections(filter_ptr);
  return envoy_dynamic_module_type_on_http_filter_request_headers_status_ContinueAndDontEndStream;
}

envoy_dynamic_module_type_on_http_filter_request_body_status
injectingRequestBody(envoy_dynamic_module_type_http_filter_envoy_ptr filter_ptr,
                     envoy_dynamic_module_type_http_filter_module_ptr, bool) {
  injectBothDirections(filter_ptr);
  return envoy_dynamic_module_type_on_http_filter_request_body_status_StopIterationNoBuffer;
}

envoy_dynamic_module_type_on_http_filter_request_trailers_status
injectingRequestTrailers(envoy_dynamic_module_type_http_filter_envoy_ptr filter_ptr,
                         envoy_dynamic_module_type_http_filter_module_ptr) {
  injectBothDirections(filter_ptr);
  return envoy_dynamic_module_type_on_http_filter_request_trailers_status_StopIteration;
}

envoy_dynamic_module_type_on_http_filter_response_headers_status
injectingResponseHeaders(envoy_dynamic_module_type_http_filter_envoy_ptr filter_ptr,
                         envoy_dynamic_module_type_http_filter_module_ptr, bool) {
  injectBothDirections(filter_ptr);
  return envoy_dynamic_module_type_on_http_filter_response_headers_status_ContinueAndDontEndStream;
}

envoy_dynamic_module_type_on_http_filter_response_body_status
injectingResponseBody(envoy_dynamic_module_type_http_filter_envoy_ptr filter_ptr,
                      envoy_dynamic_module_type_http_filter_module_ptr, bool) {
  injectBothDirections(filter_ptr);
  return envoy_dynamic_module_type_on_http_filter_response_body_status_StopIterationNoBuffer;
}

envoy_dynamic_module_type_on_http_filter_response_trailers_status
injectingResponseTrailers(envoy_dynamic_module_type_http_filter_envoy_ptr filter_ptr,
                          envoy_dynamic_module_type_http_filter_module_ptr) {
  injectBothDirections(filter_ptr);
  return envoy_dynamic_module_type_on_http_filter_response_trailers_status_StopIteration;
}

void injectingWatermark(envoy_dynamic_module_type_http_filter_envoy_ptr filter_ptr,
                        envoy_dynamic_module_type_http_filter_module_ptr) {
  injectBothDirections(filter_ptr);
}

void injectingScheduled(envoy_dynamic_module_type_http_filter_envoy_ptr filter_ptr,
                        envoy_dynamic_module_type_http_filter_module_ptr, uint64_t) {
  injectBothDirections(filter_ptr, true);
}

envoy_dynamic_module_type_on_http_filter_local_reply_status
injectingLocalReply(envoy_dynamic_module_type_http_filter_envoy_ptr filter_ptr,
                    envoy_dynamic_module_type_http_filter_module_ptr, uint32_t,
                    envoy_dynamic_module_type_envoy_buffer, bool) {
  injectBothDirections(filter_ptr);
  return envoy_dynamic_module_type_on_http_filter_local_reply_status_Continue;
}

void injectingStreamComplete(envoy_dynamic_module_type_http_filter_envoy_ptr filter_ptr,
                             envoy_dynamic_module_type_http_filter_module_ptr) {
  injectBothDirections(filter_ptr);
}

} // namespace

// A module that returns `ContinueAndDontEndStream`, or holds body data with
// `StopIterationNoBuffer`, ends or feeds the stream by injecting data from outside the filter
// chain.
class DynamicModuleHttpFilterInjectTest : public testing::Test {
public:
  void SetUp() override {
    resetTestHookStatuses();
    g_inject_request_result = true;
    g_inject_response_result = true;
    auto config_or = makeNoOpConfig(context_, *stats_scope_);
    ASSERT_OK(config_or);
    config_ = config_or.value();
    config_->on_http_filter_request_headers_ = testRequestHeaders;
    config_->on_http_filter_request_body_ = testRequestBody;
    config_->on_http_filter_request_trailers_ = testRequestTrailers;
    config_->on_http_filter_response_headers_ = testResponseHeaders;
    config_->on_http_filter_response_body_ = testResponseBody;
    config_->on_http_filter_response_trailers_ = testResponseTrailers;
    config_->on_http_filter_scheduled_ = injectingScheduled;

    filter_ = std::make_shared<DynamicModuleHttpFilter>(config_, stats_scope_->symbolTable(), 0);
    filter_->initializeInModuleFilter();
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
  }

  void TearDown() override {
    if (!filter_->isDestroyed()) {
      filter_->onDestroy();
    }
    resetTestHookStatuses();
  }

  // Ends both header-only directions with `ContinueAndDontEndStream`, as a module that adds a body
  // does.
  void continueBothHeadersWithoutTheEnd() {
    test_request_headers_status =
        envoy_dynamic_module_type_on_http_filter_request_headers_status_ContinueAndDontEndStream;
    test_response_headers_status =
        envoy_dynamic_module_type_on_http_filter_response_headers_status_ContinueAndDontEndStream;
    EXPECT_EQ(FilterHeadersStatus::ContinueAndDontEndStream,
              filter_->decodeHeaders(request_headers_, true));
    EXPECT_EQ(FilterHeadersStatus::ContinueAndDontEndStream,
              filter_->encodeHeaders(response_headers_, true));
  }

  void expectNoInjection() {
    EXPECT_CALL(decoder_callbacks_, injectDecodedDataToFilterChain(_, _)).Times(0);
    EXPECT_CALL(encoder_callbacks_, injectEncodedDataToFilterChain(_, _)).Times(0);
  }

  // Injects data without the end in both directions from outside the filter chain and checks that
  // both calls were dropped. Without the end, only the checks before the end-held one can drop it.
  void expectDataWithoutTheEndDropped() {
    void* filter_ptr = static_cast<void*>(filter_.get());
    EXPECT_FALSE(
        envoy_dynamic_module_callback_http_inject_request_data(filter_ptr, {"x", 1}, false));
    EXPECT_FALSE(
        envoy_dynamic_module_callback_http_inject_response_data(filter_ptr, {"x", 1}, false));
  }

  // Checks that both injections the hook made were dropped, and sets the results back.
  void expectBothDropped() {
    EXPECT_FALSE(g_inject_request_result);
    EXPECT_FALSE(g_inject_response_result);
    g_inject_request_result = true;
    g_inject_response_result = true;
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  Stats::IsolatedStoreImpl stats_store_;
  Stats::ScopeSharedPtr stats_scope_ = stats_store_.createScope("");
  DynamicModuleHttpFilterConfigSharedPtr config_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  std::shared_ptr<DynamicModuleHttpFilter> filter_;
  TestRequestHeaderMapImpl request_headers_{{":path", "/"}};
  TestResponseHeaderMapImpl response_headers_{{":status", "200"}};
  TestRequestTrailerMapImpl request_trailers_{{"trailer", "value"}};
  TestResponseTrailerMapImpl response_trailers_{{"trailer", "value"}};
};

// The done signal: once the headers hooks returned `ContinueAndDontEndStream`, a scheduled event
// injects each body with the end of the stream into the filters after this one.
TEST_F(DynamicModuleHttpFilterInjectTest, ScheduledEventEndsTheStreamWithInjectedData) {
  continueBothHeadersWithoutTheEnd();
  EXPECT_CALL(decoder_callbacks_, injectDecodedDataToFilterChain(_, true))
      .WillOnce([](Buffer::Instance& data, bool) { EXPECT_EQ("request", data.toString()); });
  EXPECT_CALL(encoder_callbacks_, injectEncodedDataToFilterChain(_, true))
      .WillOnce([](Buffer::Instance& data, bool) { EXPECT_EQ("response", data.toString()); });
  filter_->onScheduled(1);
  EXPECT_TRUE(g_inject_request_result);
  EXPECT_TRUE(g_inject_response_result);
}

// Data held with `StopIterationNoBuffer` goes on in pieces, and only the last ends the stream.
TEST_F(DynamicModuleHttpFilterInjectTest, InjectsHeldBodyDataInPieces) {
  EXPECT_EQ(FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  test_request_body_status =
      envoy_dynamic_module_type_on_http_filter_request_body_status_StopIterationNoBuffer;
  test_response_body_status =
      envoy_dynamic_module_type_on_http_filter_response_body_status_StopIterationNoBuffer;
  Buffer::OwnedImpl request_body("held");
  Buffer::OwnedImpl response_body("held");
  EXPECT_EQ(FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(request_body, true));
  EXPECT_EQ(FilterDataStatus::StopIterationNoBuffer, filter_->encodeData(response_body, true));

  testing::InSequence sequence;
  EXPECT_CALL(decoder_callbacks_, injectDecodedDataToFilterChain(_, false))
      .WillOnce([](Buffer::Instance& data, bool) { EXPECT_EQ("he", data.toString()); });
  EXPECT_CALL(decoder_callbacks_, injectDecodedDataToFilterChain(_, true))
      .WillOnce([](Buffer::Instance& data, bool) { EXPECT_EQ("ld", data.toString()); });
  EXPECT_CALL(encoder_callbacks_, injectEncodedDataToFilterChain(_, false))
      .WillOnce([](Buffer::Instance& data, bool) { EXPECT_EQ("held", data.toString()); });
  EXPECT_CALL(encoder_callbacks_, injectEncodedDataToFilterChain(_, true))
      .WillOnce([](Buffer::Instance& data, bool) { EXPECT_EQ("", data.toString()); });
  void* filter_ptr = static_cast<void*>(filter_.get());
  EXPECT_TRUE(envoy_dynamic_module_callback_http_inject_request_data(filter_ptr, {"he", 2}, false));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_inject_request_data(filter_ptr, {"ld", 2}, true));
  EXPECT_TRUE(
      envoy_dynamic_module_callback_http_inject_response_data(filter_ptr, {"held", 4}, false));
  EXPECT_TRUE(
      envoy_dynamic_module_callback_http_inject_response_data(filter_ptr, {nullptr, 0}, true));
}

// Once an injection ended a direction, data after it would pass the end of the stream, which the
// filter manager hands the codec on the response side, so a second end is dropped.
TEST_F(DynamicModuleHttpFilterInjectTest, DroppedAfterAnInjectionEndedTheStream) {
  continueBothHeadersWithoutTheEnd();
  EXPECT_CALL(decoder_callbacks_, injectDecodedDataToFilterChain(_, true));
  EXPECT_CALL(encoder_callbacks_, injectEncodedDataToFilterChain(_, true));
  filter_->onScheduled(1);
  EXPECT_TRUE(g_inject_request_result);
  EXPECT_TRUE(g_inject_response_result);
  filter_->onScheduled(1);
  expectBothDropped();

  // An end chunk the body hooks hold after that does not let another injection through, since
  // the end already passed the filter.
  test_request_body_status =
      envoy_dynamic_module_type_on_http_filter_request_body_status_StopIterationNoBuffer;
  test_response_body_status =
      envoy_dynamic_module_type_on_http_filter_response_body_status_StopIterationNoBuffer;
  Buffer::OwnedImpl request_body("late");
  Buffer::OwnedImpl response_body("late");
  EXPECT_EQ(FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(request_body, true));
  EXPECT_EQ(FilterDataStatus::StopIterationNoBuffer, filter_->encodeData(response_body, true));
  filter_->onScheduled(1);
  expectBothDropped();

  // Nor do trailers that the trailers hooks hold.
  test_request_trailers_status =
      envoy_dynamic_module_type_on_http_filter_request_trailers_status_StopIteration;
  test_response_trailers_status =
      envoy_dynamic_module_type_on_http_filter_response_trailers_status_StopIteration;
  EXPECT_EQ(FilterTrailersStatus::StopIteration, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(FilterTrailersStatus::StopIteration, filter_->encodeTrailers(response_trailers_));
  void* filter_ptr = static_cast<void*>(filter_.get());
  EXPECT_FALSE(envoy_dynamic_module_callback_http_inject_request_data(filter_ptr, {"x", 1}, false));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_http_inject_response_data(filter_ptr, {"x", 1}, false));
}

// The same once the end of a direction went on through the filter's own hooks.
TEST_F(DynamicModuleHttpFilterInjectTest, DroppedAfterTheEndPassedTheFilter) {
  expectNoInjection();
  EXPECT_EQ(FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, true));
  EXPECT_EQ(FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  Buffer::OwnedImpl body("body");
  EXPECT_EQ(FilterDataStatus::Continue, filter_->encodeData(body, true));
  expectDataWithoutTheEndDropped();
}

// The same with the ends in the other callbacks: the request's in its body and the response's in
// its headers.
TEST_F(DynamicModuleHttpFilterInjectTest, DroppedAfterTheEndPassedInTheOtherCallbacks) {
  expectNoInjection();
  EXPECT_EQ(FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  Buffer::OwnedImpl body("body");
  EXPECT_EQ(FilterDataStatus::Continue, filter_->decodeData(body, true));
  EXPECT_EQ(FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, true));
  expectDataWithoutTheEndDropped();
}

// Trailers end their direction, so data injected after them would follow the end of the stream.
TEST_F(DynamicModuleHttpFilterInjectTest, DroppedAfterTheTrailers) {
  continueBothHeadersWithoutTheEnd();
  expectNoInjection();
  EXPECT_EQ(FilterTrailersStatus::Continue, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(FilterTrailersStatus::Continue, filter_->encodeTrailers(response_trailers_));
  expectDataWithoutTheEndDropped();
}

// A trailers hook that holds the trailers leaves the module room to inject the body data it held
// ahead of them, but not the end of the stream, which the trailers carry. The continue that sends
// the trailers on ends the direction.
TEST_F(DynamicModuleHttpFilterInjectTest, InjectsAheadOfHeldTrailers) {
  EXPECT_EQ(FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  test_request_trailers_status =
      envoy_dynamic_module_type_on_http_filter_request_trailers_status_StopIteration;
  test_response_trailers_status =
      envoy_dynamic_module_type_on_http_filter_response_trailers_status_StopIteration;
  EXPECT_EQ(FilterTrailersStatus::StopIteration, filter_->decodeTrailers(request_trailers_));
  EXPECT_EQ(FilterTrailersStatus::StopIteration, filter_->encodeTrailers(response_trailers_));

  EXPECT_CALL(decoder_callbacks_, injectDecodedDataToFilterChain(_, false))
      .WillOnce([](Buffer::Instance& data, bool) { EXPECT_EQ("tail", data.toString()); });
  EXPECT_CALL(encoder_callbacks_, injectEncodedDataToFilterChain(_, false))
      .WillOnce([](Buffer::Instance& data, bool) { EXPECT_EQ("tail", data.toString()); });
  void* filter_ptr = static_cast<void*>(filter_.get());
  EXPECT_TRUE(
      envoy_dynamic_module_callback_http_inject_request_data(filter_ptr, {"tail", 4}, false));
  EXPECT_TRUE(
      envoy_dynamic_module_callback_http_inject_response_data(filter_ptr, {"tail", 4}, false));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_inject_request_data(filter_ptr, {"x", 1}, true));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_inject_response_data(filter_ptr, {"x", 1}, true));

  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  EXPECT_CALL(encoder_callbacks_, continueEncoding());
  filter_->continueDecoding();
  filter_->continueEncoding();
  EXPECT_FALSE(envoy_dynamic_module_callback_http_inject_request_data(filter_ptr, {"x", 1}, false));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_http_inject_response_data(filter_ptr, {"x", 1}, false));
}

// Before the end of either direction, only the filter chain iteration drops an injection from the
// response headers and trailers hooks, so these calls test that check alone.
TEST_F(DynamicModuleHttpFilterInjectTest, DroppedInsideTheResponseHooksBeforeTheEnd) {
  expectNoInjection();
  EXPECT_EQ(FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  config_->on_http_filter_response_headers_ = injectingResponseHeaders;
  filter_->encodeHeaders(response_headers_, false);
  expectBothDropped();
  config_->on_http_filter_response_trailers_ = injectingResponseTrailers;
  EXPECT_EQ(FilterTrailersStatus::StopIteration, filter_->encodeTrailers(response_trailers_));
  // The response ended with its trailers, while the request's injection had only the iteration
  // against it.
  EXPECT_FALSE(g_inject_request_result);
}

// A response headers hook the configuration disables still lets the response headers count as
// received, so the module can inject a response body it holds.
TEST_F(DynamicModuleHttpFilterInjectTest, DisabledResponseHeadersHookCountsTheHeaders) {
  config_->on_http_filter_response_headers_ = nullptr;
  EXPECT_EQ(FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_CALL(encoder_callbacks_, injectEncodedDataToFilterChain(_, false));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_inject_response_data(
      static_cast<void*>(filter_.get()), {"x", 1}, false));
}

// `ContinueAndDontEndStream` on headers that do not end the stream breaks its contract, and it does
// not let the module inject an end ahead of the body still to come.
TEST_F(DynamicModuleHttpFilterInjectTest, ContinueAndDontEndStreamWithoutTheEndHoldsNoEnd) {
  expectNoInjection();
  test_request_headers_status =
      envoy_dynamic_module_type_on_http_filter_request_headers_status_ContinueAndDontEndStream;
  test_response_headers_status =
      envoy_dynamic_module_type_on_http_filter_response_headers_status_ContinueAndDontEndStream;
  filter_->decodeHeaders(request_headers_, false);
  filter_->encodeHeaders(response_headers_, false);
  filter_->onScheduled(1);
  expectBothDropped();
}

// An injected end before the stream's own end reached the filter would leave the client's or the
// upstream's later frames behind it, so only data without the end goes on until the filter holds
// the end, here when a body hook holds the chunk that ends the stream.
TEST_F(DynamicModuleHttpFilterInjectTest, EndDroppedUntilTheFilterHoldsTheEnd) {
  EXPECT_EQ(FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  void* filter_ptr = static_cast<void*>(filter_.get());
  {
    expectNoInjection();
    EXPECT_FALSE(
        envoy_dynamic_module_callback_http_inject_request_data(filter_ptr, {"x", 1}, true));
    EXPECT_FALSE(
        envoy_dynamic_module_callback_http_inject_response_data(filter_ptr, {"x", 1}, true));
    testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);
    testing::Mock::VerifyAndClearExpectations(&encoder_callbacks_);
  }
  test_request_body_status =
      envoy_dynamic_module_type_on_http_filter_request_body_status_StopIterationNoBuffer;
  test_response_body_status =
      envoy_dynamic_module_type_on_http_filter_response_body_status_StopIterationNoBuffer;
  Buffer::OwnedImpl request_body("end");
  Buffer::OwnedImpl response_body("end");
  EXPECT_EQ(FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(request_body, true));
  EXPECT_EQ(FilterDataStatus::StopIterationNoBuffer, filter_->encodeData(response_body, true));
  EXPECT_CALL(decoder_callbacks_, injectDecodedDataToFilterChain(_, true));
  EXPECT_CALL(encoder_callbacks_, injectEncodedDataToFilterChain(_, true));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_inject_request_data(filter_ptr, {"x", 1}, true));
  EXPECT_TRUE(envoy_dynamic_module_callback_http_inject_response_data(filter_ptr, {"x", 1}, true));
}

// Injecting first passes the headers on, so before the headers reach this filter an injection
// would send them past an earlier filter that still stops them. It is dropped.
TEST_F(DynamicModuleHttpFilterInjectTest, DroppedBeforeTheHeadersReachTheFilter) {
  expectNoInjection();
  expectDataWithoutTheEndDropped();

  // The headers of one direction do not let the other through.
  EXPECT_EQ(FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers_, false));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_inject_response_data(
      static_cast<void*>(filter_.get()), {"x", 1}, false));
}

TEST_F(DynamicModuleHttpFilterInjectTest, DroppedBeforeTheRequestHeadersReachTheFilter) {
  expectNoInjection();
  EXPECT_EQ(FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers_, false));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_inject_request_data(
      static_cast<void*>(filter_.get()), {"x", 1}, false));
}

// The headers hooks run while the filter manager iterates, so an injection from inside them is
// dropped. The response headers come first so that the request headers hook has both directions'
// headers and only the iteration drops its injections.
TEST_F(DynamicModuleHttpFilterInjectTest, DroppedInsideTheHeadersHooks) {
  expectNoInjection();
  config_->on_http_filter_response_headers_ = injectingResponseHeaders;
  EXPECT_EQ(FilterHeadersStatus::ContinueAndDontEndStream,
            filter_->encodeHeaders(response_headers_, true));
  EXPECT_FALSE(g_inject_response_result);
  g_inject_response_result = true;

  config_->on_http_filter_request_headers_ = injectingRequestHeaders;
  EXPECT_EQ(FilterHeadersStatus::ContinueAndDontEndStream,
            filter_->decodeHeaders(request_headers_, true));
  expectBothDropped();
}

TEST_F(DynamicModuleHttpFilterInjectTest, DroppedInsideTheBodyAndTrailersHooks) {
  continueBothHeadersWithoutTheEnd();
  expectNoInjection();
  config_->on_http_filter_request_body_ = injectingRequestBody;
  config_->on_http_filter_request_trailers_ = injectingRequestTrailers;
  config_->on_http_filter_response_body_ = injectingResponseBody;
  config_->on_http_filter_response_trailers_ = injectingResponseTrailers;
  Buffer::OwnedImpl body("body");

  EXPECT_EQ(FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(body, false));
  expectBothDropped();
  EXPECT_EQ(FilterTrailersStatus::StopIteration, filter_->decodeTrailers(request_trailers_));
  expectBothDropped();
  EXPECT_EQ(FilterDataStatus::StopIterationNoBuffer, filter_->encodeData(body, false));
  expectBothDropped();
  EXPECT_EQ(FilterTrailersStatus::StopIteration, filter_->encodeTrailers(response_trailers_));
  expectBothDropped();
}

// The codec runs the watermark callbacks while it writes, which can be inside the filter chain.
TEST_F(DynamicModuleHttpFilterInjectTest, DroppedInsideTheWatermarkHooks) {
  continueBothHeadersWithoutTheEnd();
  expectNoInjection();
  config_->on_http_filter_downstream_above_write_buffer_high_watermark_ = injectingWatermark;
  config_->on_http_filter_downstream_below_write_buffer_low_watermark_ = injectingWatermark;
  filter_->onAboveWriteBufferHighWatermark();
  expectBothDropped();
  filter_->onBelowWriteBufferLowWatermark();
  expectBothDropped();
}

// The router runs the upstream watermark callbacks while it writes the request, which can be inside
// the filter chain, such as under an injection.
TEST_F(DynamicModuleHttpFilterInjectTest, DroppedInsideTheUpstreamWatermarkHooks) {
  continueBothHeadersWithoutTheEnd();
  expectNoInjection();
  config_->on_http_filter_upstream_above_write_buffer_high_watermark_ = injectingWatermark;
  config_->on_http_filter_upstream_below_write_buffer_low_watermark_ = injectingWatermark;
  filter_->upstreamWatermarkCallbacksForTest().onAboveWriteBufferHighWatermark();
  expectBothDropped();
  filter_->upstreamWatermarkCallbacksForTest().onBelowWriteBufferLowWatermark();
  expectBothDropped();
}

// A local reply is in progress while the local reply hook runs, and the stream is done from the
// stream complete hook on.
TEST_F(DynamicModuleHttpFilterInjectTest, DroppedInTheLocalReplyAndStreamCompleteHooks) {
  continueBothHeadersWithoutTheEnd();
  expectNoInjection();
  config_->on_http_filter_local_reply_ = injectingLocalReply;
  config_->on_http_filter_stream_complete_ = injectingStreamComplete;
  const Http::StreamFilterBase::LocalReplyData local_reply_data{Http::Code::Unauthorized,
                                                                std::nullopt, "local-reply", false};
  filter_->onLocalReply(local_reply_data);
  expectBothDropped();
  filter_->onStreamComplete();
  expectBothDropped();
  filter_->onScheduled(1);
  expectBothDropped();
}

// Once the module sent a local reply or its own response, the filter manager is encoding that
// response, so there is no stream to inject into.
TEST_F(DynamicModuleHttpFilterInjectTest, DroppedAfterTheModuleSentItsOwnResponse) {
  continueBothHeadersWithoutTheEnd();
  expectNoInjection();
  envoy_dynamic_module_callback_http_send_response_headers(static_cast<void*>(filter_.get()),
                                                           nullptr, 0, false);
  filter_->onScheduled(1);
  expectBothDropped();
}

TEST_F(DynamicModuleHttpFilterInjectTest, DroppedAfterDestroy) {
  continueBothHeadersWithoutTheEnd();
  expectNoInjection();
  filter_->onDestroy();
  void* filter_ptr = static_cast<void*>(filter_.get());
  EXPECT_FALSE(envoy_dynamic_module_callback_http_inject_request_data(filter_ptr, {"x", 1}, true));
  EXPECT_FALSE(envoy_dynamic_module_callback_http_inject_response_data(filter_ptr, {"x", 1}, true));
}

} // namespace HttpFilters
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
