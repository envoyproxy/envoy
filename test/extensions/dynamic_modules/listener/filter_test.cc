#include <functional>

#include "source/common/http/message_impl.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/filters/listener/dynamic_modules/filter.h"
#include "source/extensions/filters/listener/dynamic_modules/filter_config.h"

#include "test/extensions/dynamic_modules/pending_task.h"
#include "test/extensions/dynamic_modules/util.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/io_handle.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/mocks/upstream/thread_local_cluster.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace ListenerFilters {

using ::Envoy::StatusHelpers::HasStatusMessage;
using ::Envoy::StatusHelpers::IsOk;
using ::testing::Not;

// A simple mock implementation of ListenerFilterBuffer for testing.
class TestListenerFilterBuffer : public Network::ListenerFilterBuffer {
public:
  TestListenerFilterBuffer(Buffer::Instance& buffer) : buffer_(buffer) {}

  const Buffer::ConstRawSlice rawSlice() const override {
    Buffer::RawSliceVector slices = buffer_.getRawSlices();
    if (slices.empty()) {
      return {nullptr, 0};
    }
    return {slices[0].mem_, slices[0].len_};
  }

  bool drain(uint64_t length) override {
    if (length > buffer_.length()) {
      length = buffer_.length();
    }
    buffer_.drain(length);
    return true;
  }

private:
  Buffer::Instance& buffer_;
};

class DynamicModuleListenerFilterTest : public testing::Test {
public:
  void SetUp() override {
    auto dynamic_module = newDynamicModule(testSharedObjectPath("listener_no_op", "c"), false);
    EXPECT_OK(dynamic_module);

    auto filter_config_or_status = newDynamicModuleListenerFilterConfig(
        "test_filter", "", DefaultMetricsNamespace, std::move(dynamic_module.value()),
        cluster_manager_, *stats_.rootScope(), main_thread_dispatcher_);
    EXPECT_OK(filter_config_or_status);
    filter_config_ = filter_config_or_status.value();
    // Re-open stat creation so tests can call `define_*` from the test thread.
    filter_config_->stat_creation_frozen_ = false;

    ON_CALL(callbacks_, dispatcher()).WillByDefault(testing::ReturnRef(dispatcher));
  }

  // Runs the reentrancy probe with an inline callout completion and returns how many times the
  // module observed on_http_callout_done. The gate must keep this at zero for inline completions.
  uint64_t runInlineCalloutProbe(
      std::function<void(Http::AsyncClient::Callbacks&, Http::AsyncClient::Request&)> complete) {
    auto dynamic_module =
        newDynamicModule(testSharedObjectPath("listener_integration_test", "rust"), false);
    EXPECT_OK(dynamic_module);
    auto filter_config_or_status = newDynamicModuleListenerFilterConfig(
        "http_callout_reentrancy_probe", "", DefaultMetricsNamespace,
        std::move(dynamic_module.value()), cluster_manager_, *stats_.rootScope(),
        main_thread_dispatcher_);
    EXPECT_OK(filter_config_or_status);

    auto cluster = std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
    EXPECT_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{"callout_cluster"}))
        .WillOnce(testing::Return(cluster.get()));
    EXPECT_CALL(cluster->async_client_, send_(testing::_, testing::_, testing::_))
        .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                      const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
          testing::NiceMock<Http::MockAsyncClientRequest> req{&cluster->async_client_};
          complete(callbacks, req);
          return nullptr;
        });

    // The callout path calls shared_from_this, so the filter must be held by a shared_ptr.
    // Production wraps it in the forwarding adapter that the listener manager owns as a unique_ptr.
    auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_or_status.value());
    auto adapter = std::make_unique<SharedListenerFilterAdapter>(filter);
    EXPECT_EQ(Network::FilterStatus::Continue, adapter->onAccept(callbacks_));

    auto counter = TestUtility::findCounter(stats_, "dynamicmodulescustom.callout_done_total");
    EXPECT_NE(counter, nullptr);
    return counter == nullptr ? 0 : counter->value();
  }

  Stats::IsolatedStoreImpl stats_;
  NiceMock<Upstream::MockClusterManager> cluster_manager_;
  DynamicModuleListenerFilterConfigSharedPtr filter_config_;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher_;
  NiceMock<Network::MockListenerFilterCallbacks> callbacks_;
  NiceMock<Event::MockDispatcher> dispatcher{"worker_0"};
};

TEST_F(DynamicModuleListenerFilterTest, BasicFilterFlow) {
  auto filter = std::make_unique<DynamicModuleListenerFilter>(filter_config_);

  EXPECT_EQ(Network::FilterStatus::Continue, filter->onAccept(callbacks_));
  EXPECT_EQ(&callbacks_, filter->callbacks());
}

TEST_F(DynamicModuleListenerFilterTest, MaxReadBytes) {
  auto filter = std::make_unique<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);

  // The no_op module returns 0 for maxReadBytes.
  EXPECT_EQ(0, filter->maxReadBytes());
}

TEST_F(DynamicModuleListenerFilterTest, OnCloseDoesNotCrash) {
  auto filter = std::make_unique<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);

  // onClose should not crash.
  filter->onClose();
}

TEST_F(DynamicModuleListenerFilterTest, FilterDestroyWithIsDestroyedCheck) {
  auto filter = std::make_unique<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);

  EXPECT_FALSE(filter->isDestroyed());

  // Explicitly destroy the filter by letting it go out of scope.
  filter.reset();
}

TEST_F(DynamicModuleListenerFilterTest, FilterDestroyWithoutInitialization) {
  auto filter = std::make_unique<DynamicModuleListenerFilter>(filter_config_);
  // We are deliberately not calling initializeInModuleFilter().

  EXPECT_FALSE(filter->isDestroyed());

  // Destroy the filter without ever initializing it.
  filter.reset();
}

TEST_F(DynamicModuleListenerFilterTest, FilterWithNullInModuleFilterOnClose) {
  auto filter = std::make_unique<DynamicModuleListenerFilter>(filter_config_);
  // Deliberately not calling initializeInModuleFilter().

  // onClose should not crash with null in_module_filter_.
  filter->onClose();
}

TEST_F(DynamicModuleListenerFilterTest, OnAcceptWithNullInModuleFilterClosesSocket) {
  auto dynamic_module =
      newDynamicModule(testSharedObjectPath("listener_filter_new_fail", "c"), false);
  EXPECT_OK(dynamic_module);

  auto filter_config_or_status = newDynamicModuleListenerFilterConfig(
      "test_filter", "", DefaultMetricsNamespace, std::move(dynamic_module.value()),
      cluster_manager_, *stats_.rootScope(), main_thread_dispatcher_);
  EXPECT_OK(filter_config_or_status);
  auto filter_config = filter_config_or_status.value();

  auto filter = std::make_unique<DynamicModuleListenerFilter>(filter_config);

  // Create a real mock io handle so we can verify close is called.
  auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
  auto* mock_io_handle_ptr = mock_io_handle.get();
  EXPECT_CALL(*mock_io_handle_ptr, close())
      .WillOnce(testing::Return(Api::IoCallUint64Result(0, Api::IoError::none())));

  // Replace the io_handle and update the ioHandle() mock to return a reference to it.
  callbacks_.socket_.io_handle_ = std::move(mock_io_handle);
  ON_CALL(callbacks_.socket_, ioHandle())
      .WillByDefault(testing::ReturnRef(*callbacks_.socket_.io_handle_));

  // When in_module_filter_ is null, onAccept should close the socket and return StopIteration.
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter->onAccept(callbacks_));
}

TEST_F(DynamicModuleListenerFilterTest, OnDataWithNullInModuleFilter) {
  auto filter = std::make_unique<DynamicModuleListenerFilter>(filter_config_);
  // Deliberately not calling initializeInModuleFilter().

  Buffer::OwnedImpl buffer("test data");
  TestListenerFilterBuffer test_buffer(buffer);

  // When in_module_filter_ is null, onData should return Continue.
  EXPECT_EQ(Network::FilterStatus::Continue, filter->onData(test_buffer));
}

TEST_F(DynamicModuleListenerFilterTest, OnDataWithBuffer) {
  auto filter = std::make_unique<DynamicModuleListenerFilter>(filter_config_);

  filter->onAccept(callbacks_);

  Buffer::OwnedImpl buffer("test data");
  TestListenerFilterBuffer test_buffer(buffer);

  // The no_op module returns Continue for onData.
  EXPECT_EQ(Network::FilterStatus::Continue, filter->onData(test_buffer));

  // currentBuffer should be null after onData completes.
  EXPECT_EQ(nullptr, filter->currentBuffer());
}

TEST_F(DynamicModuleListenerFilterTest, FilterWithNullInModuleFilterMaxReadBytes) {
  auto filter = std::make_unique<DynamicModuleListenerFilter>(filter_config_);
  // Deliberately not calling initializeInModuleFilter().

  // maxReadBytes should return 0 when in_module_filter_ is null.
  EXPECT_EQ(0, filter->maxReadBytes());
}

TEST_F(DynamicModuleListenerFilterTest, CallbackAccessor) {
  auto filter = std::make_unique<DynamicModuleListenerFilter>(filter_config_);

  // Before onAccept, callbacks should be null.
  EXPECT_EQ(nullptr, filter->callbacks());

  NiceMock<Network::MockListenerFilterCallbacks> callbacks_;
  NiceMock<Event::MockDispatcher> dispatcher{"worker_0"};
  ON_CALL(callbacks_, dispatcher()).WillByDefault(testing::ReturnRef(dispatcher));
  filter->onAccept(callbacks_);

  // After onAccept, callbacks should be set.
  EXPECT_EQ(&callbacks_, filter->callbacks());
}

TEST_F(DynamicModuleListenerFilterTest, GetFilterConfig) {
  auto filter = std::make_unique<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);

  // Verify getFilterConfig() returns the correct config.
  const auto& config = filter->getFilterConfig();
  EXPECT_NE(nullptr, config.in_module_config_);
}

TEST(DynamicModuleListenerFilterConfigTest, ConfigInitialization) {
  Stats::IsolatedStoreImpl stats;
  NiceMock<Upstream::MockClusterManager> cluster_manager;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher;
  auto dynamic_module = newDynamicModule(testSharedObjectPath("listener_no_op", "c"), false);
  EXPECT_OK(dynamic_module);

  auto filter_config_or_status = newDynamicModuleListenerFilterConfig(
      "test_filter", "some_config", DefaultMetricsNamespace, std::move(dynamic_module.value()),
      cluster_manager, *stats.rootScope(), main_thread_dispatcher);
  EXPECT_OK(filter_config_or_status);

  auto config = filter_config_or_status.value();
  EXPECT_NE(nullptr, config->in_module_config_);
  EXPECT_NE(nullptr, config->on_listener_filter_config_destroy_);
  EXPECT_NE(nullptr, config->on_listener_filter_new_);
  EXPECT_NE(nullptr, config->on_listener_filter_on_accept_);
  EXPECT_NE(nullptr, config->on_listener_filter_on_data_);
  EXPECT_NE(nullptr, config->on_listener_filter_on_close_);
  EXPECT_NE(nullptr, config->on_listener_filter_get_max_read_bytes_);
  EXPECT_NE(nullptr, config->on_listener_filter_destroy_);
}

TEST(DynamicModuleListenerFilterConfigTest, MissingSymbols) {
  Stats::IsolatedStoreImpl stats;
  NiceMock<Upstream::MockClusterManager> cluster_manager;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher;
  // Use the HTTP filter no_op module which lacks listener filter symbols.
  auto dynamic_module = newDynamicModule(testSharedObjectPath("no_op", "c"), false);
  EXPECT_OK(dynamic_module);

  auto filter_config_or_status = newDynamicModuleListenerFilterConfig(
      "test_filter", "", DefaultMetricsNamespace, std::move(dynamic_module.value()),
      cluster_manager, *stats.rootScope(), main_thread_dispatcher);
  EXPECT_THAT(filter_config_or_status, Not(IsOk()));
}

TEST(DynamicModuleListenerFilterConfigTest, ConfigInitializationFailure) {
  Stats::IsolatedStoreImpl stats;
  NiceMock<Upstream::MockClusterManager> cluster_manager;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher;
  // Use a module that returns nullptr from config_new.
  auto dynamic_module =
      newDynamicModule(testSharedObjectPath("listener_config_new_fail", "c"), false);
  EXPECT_OK(dynamic_module);

  auto filter_config_or_status = newDynamicModuleListenerFilterConfig(
      "test_filter", "", DefaultMetricsNamespace, std::move(dynamic_module.value()),
      cluster_manager, *stats.rootScope(), main_thread_dispatcher);
  EXPECT_THAT(filter_config_or_status,
              HasStatusMessage(testing::HasSubstr("Failed to initialize")));
}

TEST(DynamicModuleListenerFilterConfigTest, StopIterationStatus) {
  Stats::IsolatedStoreImpl stats;
  NiceMock<Upstream::MockClusterManager> cluster_manager;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher;
  auto dynamic_module =
      newDynamicModule(testSharedObjectPath("listener_stop_iteration", "c"), false);
  EXPECT_OK(dynamic_module);

  auto filter_config_or_status = newDynamicModuleListenerFilterConfig(
      "test_filter", "", DefaultMetricsNamespace, std::move(dynamic_module.value()),
      cluster_manager, *stats.rootScope(), main_thread_dispatcher);
  EXPECT_OK(filter_config_or_status);
  auto config = filter_config_or_status.value();

  auto filter = std::make_unique<DynamicModuleListenerFilter>(config);

  NiceMock<Network::MockListenerFilterCallbacks> callbacks;
  NiceMock<Event::MockDispatcher> dispatcher{"worker_0"};
  ON_CALL(callbacks, dispatcher()).WillByDefault(testing::ReturnRef(dispatcher));

  // onAccept should return StopIteration.
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter->onAccept(callbacks));

  // maxReadBytes should return 1024 (value defined in listener_stop_iteration.c).
  EXPECT_EQ(1024, filter->maxReadBytes());
}

TEST(DynamicModuleListenerFilterConfigTest, OnDataStopIterationStatus) {
  Stats::IsolatedStoreImpl stats;
  NiceMock<Upstream::MockClusterManager> cluster_manager;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher;
  auto dynamic_module =
      newDynamicModule(testSharedObjectPath("listener_stop_iteration", "c"), false);
  EXPECT_OK(dynamic_module);

  auto filter_config_or_status = newDynamicModuleListenerFilterConfig(
      "test_filter", "", DefaultMetricsNamespace, std::move(dynamic_module.value()),
      cluster_manager, *stats.rootScope(), main_thread_dispatcher);
  EXPECT_OK(filter_config_or_status);
  auto config = filter_config_or_status.value();

  NiceMock<Network::MockListenerFilterCallbacks> callbacks;
  NiceMock<Event::MockDispatcher> dispatcher{"worker_0"};
  ON_CALL(callbacks, dispatcher()).WillByDefault(testing::ReturnRef(dispatcher));

  auto filter = std::make_unique<DynamicModuleListenerFilter>(config);
  filter->onAccept(callbacks);

  Buffer::OwnedImpl buffer("test data");
  TestListenerFilterBuffer test_buffer(buffer);

  // onData should return StopIteration for the stop_iteration module.
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter->onData(test_buffer));
}

TEST_F(DynamicModuleListenerFilterTest, MetricsCounterDefineAndIncrement) {
  // Test that we can define and increment a counter via the config.
  envoy_dynamic_module_type_module_buffer name = {.ptr = "test_counter", .length = 12};
  size_t counter_id = 0;

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_config_define_counter(
                static_cast<void*>(filter_config_.get()), name, &counter_id));
  EXPECT_EQ(1, counter_id);

  auto filter = std::make_unique<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_increment_counter(
                static_cast<void*>(filter.get()), counter_id, 5));

  // Verify the counter value.
  auto counter = TestUtility::findCounter(stats_, "dynamicmodulescustom.test_counter");
  ASSERT_NE(nullptr, counter);
  EXPECT_EQ(5, counter->value());
}

TEST_F(DynamicModuleListenerFilterTest, MetricsGaugeDefineAndManipulate) {
  // Test that we can define and manipulate a gauge via the config.
  envoy_dynamic_module_type_module_buffer name = {.ptr = "test_gauge", .length = 10};
  size_t gauge_id = 0;

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_config_define_gauge(
                static_cast<void*>(filter_config_.get()), name, &gauge_id));
  EXPECT_EQ(1, gauge_id);

  auto filter = std::make_unique<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_set_gauge(
                static_cast<void*>(filter.get()), gauge_id, 100));

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_increment_gauge(
                static_cast<void*>(filter.get()), gauge_id, 10));

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_decrement_gauge(
                static_cast<void*>(filter.get()), gauge_id, 5));

  // Verify the gauge value: 100 + 10 - 5 = 105.
  auto gauge = TestUtility::findGauge(stats_, "dynamicmodulescustom.test_gauge");
  ASSERT_NE(nullptr, gauge);
  EXPECT_EQ(105, gauge->value());
}

TEST_F(DynamicModuleListenerFilterTest, MetricsHistogramDefineAndRecord) {
  // Test that we can define and record values in a histogram via the config.
  envoy_dynamic_module_type_module_buffer name = {.ptr = "test_histogram", .length = 14};
  size_t histogram_id = 0;

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_config_define_histogram(
                static_cast<void*>(filter_config_.get()), name, &histogram_id));
  EXPECT_EQ(1, histogram_id);

  auto filter = std::make_unique<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_record_histogram_value(
                static_cast<void*>(filter.get()), histogram_id, 42));

  // Histograms don't expose a simple value to check, but we verify no error.
}

TEST_F(DynamicModuleListenerFilterTest, MetricsInvalidId) {
  auto filter = std::make_unique<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);

  // Test that using an invalid ID returns an error.
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_listener_filter_increment_counter(
                static_cast<void*>(filter.get()), 999, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_listener_filter_set_gauge(
                static_cast<void*>(filter.get()), 999, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_listener_filter_increment_gauge(
                static_cast<void*>(filter.get()), 999, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_listener_filter_decrement_gauge(
                static_cast<void*>(filter.get()), 999, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_listener_filter_record_histogram_value(
                static_cast<void*>(filter.get()), 999, 1));
}

// The listener manager owns filters as a unique_ptr, so the adapter holds the filter in a
// shared_ptr and forwards every ListenerFilter method to it. Shared ownership is what lets the
// async callout and scheduler paths call shared_from_this. The integration test is the guard for
// the production factory wiring.
TEST_F(DynamicModuleListenerFilterTest, AdapterForwardsAndOwnsFilter) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  std::weak_ptr<DynamicModuleListenerFilter> weak = filter;
  auto adapter = std::make_unique<SharedListenerFilterAdapter>(filter);

  EXPECT_EQ(Network::FilterStatus::Continue, adapter->onAccept(callbacks_));
  EXPECT_EQ(&callbacks_, filter->callbacks());

  Buffer::OwnedImpl buffer("test data");
  TestListenerFilterBuffer test_buffer(buffer);
  EXPECT_EQ(Network::FilterStatus::Continue, adapter->onData(test_buffer));
  EXPECT_EQ(filter->maxReadBytes(), adapter->maxReadBytes());
  adapter->onClose();

  // The adapter holds the only remaining strong reference and releases it on destruction.
  filter.reset();
  EXPECT_FALSE(weak.expired());
  adapter.reset();
  EXPECT_TRUE(weak.expired());
}

// The async client can complete a callout inline, before send returns a request handle, while the
// module is still inside the hook that issued the callout. The filter must not call back into the
// module in that window. An inline reset exercises the onFailure gate.
TEST_F(DynamicModuleListenerFilterTest, HttpCalloutInlineFailureDoesNotReenterModule) {
  EXPECT_EQ(0, runInlineCalloutProbe(
                   [](Http::AsyncClient::Callbacks& callbacks, Http::AsyncClient::Request& req) {
                     callbacks.onFailure(req, Http::AsyncClient::FailureReason::Reset);
                   }));
}

// An inline response, such as a local reply from a cluster with no healthy hosts, exercises the
// onSuccess gate on the same inline window.
TEST_F(DynamicModuleListenerFilterTest, HttpCalloutInlineSuccessDoesNotReenterModule) {
  EXPECT_EQ(
      0, runInlineCalloutProbe([](Http::AsyncClient::Callbacks& callbacks,
                                  Http::AsyncClient::Request& req) {
        Http::ResponseMessagePtr response(new Http::ResponseMessageImpl(
            Http::ResponseHeaderMapPtr{new Http::TestResponseHeaderMapImpl{{":status", "503"}}}));
        callbacks.onSuccess(req, std::move(response));
      }));
}

class DynamicModuleListenerFilterLanguageTest : public DynamicModuleListenerFilterTest,
                                                public testing::WithParamInterface<std::string> {};

#ifndef __SANITIZE_ADDRESS__
auto DynamicModuleListenerFilterLanguageTestValues = testing::Values("rust", "go", "cpp");
#else
auto DynamicModuleListenerFilterLanguageTestValues = testing::Values("rust", "go");
#endif

INSTANTIATE_TEST_SUITE_P(Languages, DynamicModuleListenerFilterLanguageTest,
                         DynamicModuleListenerFilterLanguageTestValues,
                         DynamicModuleTestLanguages::languageParamToTestName);

// Each SDK sets a namespace from a serialized google.protobuf.Struct and a typed namespace from a
// serialized google.protobuf.Any on accept.
TEST_P(DynamicModuleListenerFilterLanguageTest, DynamicMetadata) {
  auto dynamic_module =
      newDynamicModule(testSharedObjectPath("listener_integration_test", GetParam()), false);
  EXPECT_OK(dynamic_module);
  auto filter_config_or_status = newDynamicModuleListenerFilterConfig(
      "dynamic_metadata", "", DefaultMetricsNamespace, std::move(dynamic_module.value()),
      cluster_manager_, *stats_.rootScope(), main_thread_dispatcher_);
  EXPECT_OK(filter_config_or_status);

  // The filter reads metadata through the callbacks and writes it through both the callbacks and
  // the stream info, so both share one metadata object.
  auto& metadata = callbacks_.stream_info_.metadata_;
  ON_CALL(callbacks_, dynamicMetadata()).WillByDefault(testing::ReturnRef(metadata));
  ON_CALL(callbacks_, setDynamicMetadata(testing::_, testing::_))
      .WillByDefault([&metadata](const std::string& name, const Protobuf::Struct& value) {
        (*metadata.mutable_filter_metadata())[name].MergeFrom(value);
      });
  auto filter = std::make_unique<DynamicModuleListenerFilter>(filter_config_or_status.value());
  EXPECT_EQ(Network::FilterStatus::Continue, filter->onAccept(callbacks_));

  ASSERT_TRUE(metadata.filter_metadata().contains("dynamic_modules.struct"));
  EXPECT_EQ(
      "v", metadata.filter_metadata().at("dynamic_modules.struct").fields().at("k").string_value());
  ASSERT_TRUE(metadata.typed_filter_metadata().contains("dynamic_modules.typed"));
  const auto& typed_metadata = metadata.typed_filter_metadata().at("dynamic_modules.typed");
  EXPECT_EQ("t/x", typed_metadata.type_url());
  EXPECT_EQ(std::string("\x01\x02", 2), typed_metadata.value());
}

#ifndef __SANITIZE_ADDRESS__
// A filter and a filter configuration of the C++ SDK whose onDestroy throws, such as on an
// allocation that the memory limit of the module refuses, are freed anyway.
TEST_F(DynamicModuleListenerFilterTest, CppFreesFilterAndConfigWhoseOnDestroyThrows) {
  const std::string path = testSharedObjectPath("listener_integration_test", "cpp");
  // A second handle keeps the module loaded, so that its counters stay readable after the
  // configuration closes its own.
  auto counters = newDynamicModule(path, false);
  ASSERT_OK(counters);
  auto freed_filters =
      counters.value()->getFunctionPointer<uint64_t (*)()>("throw_on_destroy_freed_filters");
  auto freed_factories =
      counters.value()->getFunctionPointer<uint64_t (*)()>("throw_on_destroy_freed_factories");
  ASSERT_OK(freed_filters);
  ASSERT_OK(freed_factories);
  const uint64_t filters_before = freed_filters.value()();
  const uint64_t factories_before = freed_factories.value()();

  auto dynamic_module = newDynamicModule(path, false);
  ASSERT_OK(dynamic_module);
  auto filter_config_or_status = newDynamicModuleListenerFilterConfig(
      "throw_on_destroy", "", DefaultMetricsNamespace, std::move(dynamic_module.value()),
      cluster_manager_, *stats_.rootScope(), main_thread_dispatcher_);
  ASSERT_OK(filter_config_or_status);
  DynamicModuleListenerFilterConfigSharedPtr filter_config = filter_config_or_status.value();
  filter_config_or_status = absl::InternalError("released");
  auto filter = std::make_unique<DynamicModuleListenerFilter>(filter_config);
  EXPECT_EQ(Network::FilterStatus::Continue, filter->onAccept(callbacks_));

  filter.reset();
  EXPECT_EQ(filters_before + 1, freed_filters.value()());
  filter_config.reset();
  EXPECT_EQ(factories_before + 1, freed_factories.value()());
}
#endif

TEST_P(DynamicModuleListenerFilterLanguageTest, TasksThatNeverRunAreReleased) {
  if (GetParam() == "rust") {
    GTEST_SKIP() << "the Rust SDK schedules event ids, which hold nothing";
  }
  ON_CALL(dispatcher, post(testing::_)).WillByDefault([](Event::PostCb) {});
  ON_CALL(main_thread_dispatcher_, post(testing::_)).WillByDefault([](Event::PostCb) {});
  // Envoy closes the socket of a connection whose filter the module did not create.
  auto io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
  ON_CALL(*io_handle, close()).WillByDefault([]() {
    return Api::IoCallUint64Result(0, Api::IoError::none());
  });
  callbacks_.socket_.io_handle_ = std::move(io_handle);
  ON_CALL(callbacks_.socket_, ioHandle())
      .WillByDefault(testing::ReturnRef(*callbacks_.socket_.io_handle_));

  PendingTaskModule(testSharedObjectPath("listener_integration_test", GetParam()))
      .expectFiltersReleased(
          GetParam(),
          [&](DynamicModulePtr module, const std::string& mode) {
            return newDynamicModuleListenerFilterConfig(
                "pending_task", mode, DefaultMetricsNamespace, std::move(module), cluster_manager_,
                *stats_.rootScope(), main_thread_dispatcher_);
          },
          [&](const DynamicModuleListenerFilterConfigSharedPtr& config, const std::string&) {
            auto filter = std::make_shared<DynamicModuleListenerFilter>(config);
            EXPECT_EQ(Network::FilterStatus::StopIteration, filter->onAccept(callbacks_));
            return std::weak_ptr<void>(filter->ensureSchedulerTarget());
          });
}

} // namespace ListenerFilters
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
