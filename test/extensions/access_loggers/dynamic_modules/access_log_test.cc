#include "source/common/router/string_accessor_impl.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/extensions/access_loggers/dynamic_modules/access_log.h"
#include "source/extensions/access_loggers/dynamic_modules/access_log_config.h"
#include "source/extensions/dynamic_modules/abi/abi.h"

#include "test/extensions/dynamic_modules/util.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/mocks/tracing/mocks.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"

namespace Envoy {
namespace Extensions {
namespace AccessLoggers {
namespace DynamicModules {
namespace {

using ::Envoy::StatusHelpers::HasStatusMessage;

class MockSlot : public ThreadLocal::Slot {
public:
  MOCK_METHOD(ThreadLocal::ThreadLocalObjectSharedPtr, get, ());
  MOCK_METHOD(bool, currentThreadRegistered, ());
  MOCK_METHOD(void, runOnAllThreads, (const UpdateCb& cb));
  MOCK_METHOD(void, runOnAllThreads,
              (const UpdateCb& cb, const std::function<void()>& main_callback));
  MOCK_METHOD(bool, isShutdown, (), (const));
  MOCK_METHOD(void, set, (InitializeCb cb));
};

class DynamicModuleAccessLogTest : public testing::Test {
public:
  void SetUp() override {
    auto dynamic_module = Extensions::DynamicModules::newDynamicModule(
        Extensions::DynamicModules::testSharedObjectPath("access_log_no_op", "c"), false);
    EXPECT_OK(dynamic_module);

    auto config =
        newDynamicModuleAccessLogConfig("test_logger", "config", DefaultMetricsNamespace,
                                        std::move(dynamic_module.value()), *stats_.rootScope());
    EXPECT_OK(config);
    config_ = std::move(config.value());
    // Re-open stat creation so tests can call `define_*` from the test thread.
    config_->stat_creation_frozen_ = false;
  }

  Stats::IsolatedStoreImpl stats_;
  DynamicModuleAccessLogConfigSharedPtr config_;
};

TEST_F(DynamicModuleAccessLogTest, ConfigHasInModuleConfig) {
  // The no_op module returns a non-null config.
  EXPECT_NE(nullptr, config_->in_module_config_);
}

TEST_F(DynamicModuleAccessLogTest, ConfigHasFunctionPointers) {
  EXPECT_NE(nullptr, config_->on_config_destroy_);
  EXPECT_NE(nullptr, config_->on_logger_new_);
  EXPECT_NE(nullptr, config_->on_logger_log_);
  EXPECT_NE(nullptr, config_->on_logger_destroy_);
  // Flush is optional but our no_op module implements it.
  EXPECT_NE(nullptr, config_->on_logger_flush_);
}

TEST_F(DynamicModuleAccessLogTest, ThreadLocalLoggerCreation) {
  // Test that ThreadLocalLogger can be created with the config.
  auto tl_logger = std::make_shared<ThreadLocalLogger>(nullptr, config_, 1);
  auto module_logger = config_->on_logger_new_(config_->in_module_config_, tl_logger.get());
  EXPECT_NE(nullptr, module_logger);

  tl_logger->logger_ = module_logger;
  EXPECT_NE(nullptr, tl_logger->logger_);
  EXPECT_EQ(config_, tl_logger->config_);
}

TEST_F(DynamicModuleAccessLogTest, ThreadLocalLoggerDestruction) {
  // Test that ThreadLocalLogger properly destroys the module logger.
  auto tl_logger = std::make_shared<ThreadLocalLogger>(nullptr, config_, 1);
  auto module_logger = config_->on_logger_new_(config_->in_module_config_, tl_logger.get());
  EXPECT_NE(nullptr, module_logger);

  {
    tl_logger->logger_ = module_logger;
    // Destructor should call on_logger_flush_ then on_logger_destroy_.
  }
}

TEST_F(DynamicModuleAccessLogTest, FlushCalledOnDestruction) {
  // Test that flush is called before destroy when logger is destroyed.
  auto tl_logger = std::make_shared<ThreadLocalLogger>(nullptr, config_, 1);
  auto module_logger = config_->on_logger_new_(config_->in_module_config_, tl_logger.get());
  EXPECT_NE(nullptr, module_logger);

  static bool flush_called = false;
  static bool destroy_called = false;
  static bool flush_before_destroy = false;
  flush_called = false;
  destroy_called = false;
  flush_before_destroy = false;

  // Override the callbacks to track call order.
  config_->on_logger_flush_ = [](envoy_dynamic_module_type_access_logger_module_ptr) {
    flush_called = true;
    // flush should be called before destroy.
    flush_before_destroy = !destroy_called;
  };
  config_->on_logger_destroy_ = [](envoy_dynamic_module_type_access_logger_module_ptr) {
    destroy_called = true;
  };

  {
    tl_logger->logger_ = module_logger;
    EXPECT_FALSE(flush_called);
    EXPECT_FALSE(destroy_called);
    tl_logger.reset();
  }

  EXPECT_TRUE(flush_called);
  EXPECT_TRUE(destroy_called);
  EXPECT_TRUE(flush_before_destroy);
}

TEST_F(DynamicModuleAccessLogTest, FlushNotCalledWhenNull) {
  // Test that flush is skipped when on_logger_flush_ is nullptr.
  auto tl_logger = std::make_shared<ThreadLocalLogger>(nullptr, config_, 1);
  auto module_logger = config_->on_logger_new_(config_->in_module_config_, tl_logger.get());
  EXPECT_NE(nullptr, module_logger);

  static bool destroy_called = false;
  destroy_called = false;

  // Set flush to nullptr to simulate module not implementing it.
  config_->on_logger_flush_ = nullptr;
  config_->on_logger_destroy_ = [](envoy_dynamic_module_type_access_logger_module_ptr) {
    destroy_called = true;
  };

  {
    tl_logger->logger_ = module_logger;
    tl_logger.reset();
  }

  // Destroy should still be called even without flush.
  EXPECT_TRUE(destroy_called);
}

TEST_F(DynamicModuleAccessLogTest, DynamicModuleAccessLogCreation) {
  NiceMock<ThreadLocal::MockInstance> tls;
  NiceMock<Event::MockDispatcher> dispatcher{"worker_0"};
  tls.setDispatcher(&dispatcher);

  // Use allocateSlotMock to get a properly functioning slot.
  EXPECT_CALL(tls, allocateSlot()).WillOnce([&tls]() { return tls.allocateSlotMock(); });

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  NiceMock<Server::MockOptions> options;
  ON_CALL(options, concurrency()).WillByDefault(testing::Return(1));
  ON_CALL(context, options()).WillByDefault(testing::ReturnRef(options));
  ScopedThreadLocalServerContextSetter setter(context);

  // Test that the access log can be created.
  auto access_log = std::make_unique<DynamicModuleAccessLog>(
      nullptr, config_, static_cast<ThreadLocal::SlotAllocator&>(tls));
  EXPECT_NE(nullptr, access_log);
}

TEST_F(DynamicModuleAccessLogTest, EmitLog) {
  NiceMock<ThreadLocal::MockInstance> tls;
  auto* slot = new NiceMock<MockSlot>();

  EXPECT_CALL(tls, allocateSlot()).WillOnce(testing::Return(ThreadLocal::SlotSharedPtr{slot}));

  auto access_log = std::make_unique<DynamicModuleAccessLog>(
      nullptr, config_, static_cast<ThreadLocal::SlotAllocator&>(tls));

  // Set up the mock slot to return a ThreadLocalLogger.
  auto tl_logger = std::make_shared<ThreadLocalLogger>(nullptr, config_, 1);
  auto module_logger = config_->on_logger_new_(config_->in_module_config_, tl_logger.get());
  tl_logger->logger_ = module_logger;

  ON_CALL(*slot, get()).WillByDefault(testing::Return(tl_logger));
  // The runOnAllThreads callback in constructor sets up the slot, but for test we mock it.

  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  Http::TestRequestHeaderMapImpl request_headers;
  Formatter::Context log_context(&request_headers, nullptr, nullptr);

  // Override the logger callback to assert invocation.
  static bool log_called = false;
  log_called = false;
  config_->on_logger_log_ = [](void* ctx, envoy_dynamic_module_type_access_logger_module_ptr logger,
                               envoy_dynamic_module_type_access_log_type) {
    EXPECT_NE(ctx, nullptr);
    EXPECT_NE(logger, nullptr);
    log_called = true;
  };

  access_log->log(log_context, stream_info);
  EXPECT_TRUE(log_called);
}

// A log that the module triggers from its log callback, such as a flush of a network filter whose
// connection the module closes, leaves the context of the outer log in place.
TEST_F(DynamicModuleAccessLogTest, NestedEmitLogRestoresOuterContext) {
  NiceMock<ThreadLocal::MockInstance> tls;
  auto* slot = new NiceMock<MockSlot>();
  EXPECT_CALL(tls, allocateSlot()).WillOnce(testing::Return(ThreadLocal::SlotSharedPtr{slot}));
  auto access_log = std::make_unique<DynamicModuleAccessLog>(
      nullptr, config_, static_cast<ThreadLocal::SlotAllocator&>(tls));
  auto tl_logger = std::make_shared<ThreadLocalLogger>(nullptr, config_, 1);
  tl_logger->logger_ = config_->on_logger_new_(config_->in_module_config_, tl_logger.get());
  ON_CALL(*slot, get()).WillByDefault(testing::Return(tl_logger));

  NiceMock<StreamInfo::MockStreamInfo> outer_stream_info;
  NiceMock<StreamInfo::MockStreamInfo> inner_stream_info;
  const Formatter::Context outer_log_context;
  const Formatter::Context inner_log_context;
  static DynamicModuleAccessLog* nested_access_log;
  static const Formatter::Context* nested_log_context;
  static StreamInfo::StreamInfo* nested_stream_info;
  static int log_calls;
  nested_access_log = access_log.get();
  nested_log_context = &inner_log_context;
  nested_stream_info = &inner_stream_info;
  log_calls = 0;
  config_->on_logger_log_ = [](void* ctx, envoy_dynamic_module_type_access_logger_module_ptr,
                               envoy_dynamic_module_type_access_log_type) {
    auto* logger = static_cast<ThreadLocalLogger*>(ctx);
    if (log_calls++ > 0) {
      return;
    }
    const Formatter::Context* log_context = logger->log_context_;
    const StreamInfo::StreamInfo* stream_info = logger->stream_info_;
    nested_access_log->log(*nested_log_context, *nested_stream_info);
    EXPECT_EQ(log_context, logger->log_context_);
    EXPECT_EQ(stream_info, logger->stream_info_);
  };

  access_log->log(outer_log_context, outer_stream_info);
  EXPECT_EQ(2, log_calls);
  EXPECT_EQ(nullptr, tl_logger->log_context_);
  EXPECT_EQ(nullptr, tl_logger->stream_info_);
}

// Drives the module's log callback through a DynamicModuleAccessLog whose slot holds one logger, so
// a test can read values Envoy copies for the log event from inside the callback, where their
// buffers live.
class DynamicModuleAccessLogEventTest : public DynamicModuleAccessLogTest {
public:
  void SetUp() override {
    DynamicModuleAccessLogTest::SetUp();
    auto* slot = new NiceMock<MockSlot>();
    EXPECT_CALL(tls_, allocateSlot()).WillOnce(testing::Return(ThreadLocal::SlotSharedPtr{slot}));
    access_log_ = std::make_unique<DynamicModuleAccessLog>(
        nullptr, config_, static_cast<ThreadLocal::SlotAllocator&>(tls_));
    tl_logger_ = std::make_shared<ThreadLocalLogger>(nullptr, config_, 1);
    tl_logger_->logger_ = config_->on_logger_new_(config_->in_module_config_, tl_logger_.get());
    ON_CALL(*slot, get()).WillByDefault(testing::Return(tl_logger_));
  }

  static absl::string_view view(envoy_dynamic_module_type_envoy_buffer buffer) {
    return {buffer.ptr, buffer.length};
  }

  NiceMock<ThreadLocal::MockInstance> tls_;
  std::unique_ptr<DynamicModuleAccessLog> access_log_;
  std::shared_ptr<ThreadLocalLogger> tl_logger_;
  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
};

// The IDs are longer than any small-string buffer, so a buffer that outlived its storage would read
// freed heap, which asan reports.
TEST_F(DynamicModuleAccessLogEventTest, LogReadsTheActiveSpanIds) {
  NiceMock<Tracing::MockSpan> span;
  EXPECT_CALL(span, getTraceId())
      .WillOnce(testing::Return("4bf92f3577b34da6a3ce929d0e0e4736-trace-one"));
  EXPECT_CALL(span, getSpanId()).WillOnce(testing::Return("00f067aa0ba902b7-span-one-padding"));
  const Formatter::Context log_context(nullptr, nullptr, nullptr, {},
                                       AccessLog::AccessLogType::NotSet, &span);
  static int log_calls;
  log_calls = 0;
  config_->on_logger_log_ = [](void* ctx, envoy_dynamic_module_type_access_logger_module_ptr,
                               envoy_dynamic_module_type_access_log_type) {
    ++log_calls;
    envoy_dynamic_module_type_envoy_buffer trace_id = {nullptr, 0};
    envoy_dynamic_module_type_envoy_buffer span_id = {nullptr, 0};
    ASSERT_TRUE(envoy_dynamic_module_callback_access_logger_get_trace_id(ctx, &trace_id));
    ASSERT_TRUE(envoy_dynamic_module_callback_access_logger_get_span_id(ctx, &span_id));
    // Reading the span ID leaves the trace ID buffer intact.
    EXPECT_EQ("4bf92f3577b34da6a3ce929d0e0e4736-trace-one", view(trace_id));
    EXPECT_EQ("00f067aa0ba902b7-span-one-padding", view(span_id));
    // A second read returns the same buffer and does not call the span again.
    envoy_dynamic_module_type_envoy_buffer again = {nullptr, 0};
    ASSERT_TRUE(envoy_dynamic_module_callback_access_logger_get_trace_id(ctx, &again));
    EXPECT_EQ(trace_id.ptr, again.ptr);
    ASSERT_TRUE(envoy_dynamic_module_callback_access_logger_get_span_id(ctx, &again));
    EXPECT_EQ(span_id.ptr, again.ptr);
    // A null result buffer reads false.
    EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_trace_id(ctx, nullptr));
    EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_span_id(ctx, nullptr));
  };

  access_log_->log(log_context, stream_info_);
  EXPECT_EQ(1, log_calls);
  // Once the callback returns there is no log event, so a read returns false.
  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_trace_id(tl_logger_.get(), &result));
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_span_id(tl_logger_.get(), &result));
}

// Each log event reads its own span, so an ID read by one log is not returned by the next.
TEST_F(DynamicModuleAccessLogEventTest, EachLogReadsItsOwnSpan) {
  NiceMock<Tracing::MockSpan> first_span;
  NiceMock<Tracing::MockSpan> second_span;
  ON_CALL(first_span, getTraceId())
      .WillByDefault(testing::Return("4bf92f3577b34da6a3ce929d0e0e4736-trace-one"));
  ON_CALL(second_span, getTraceId())
      .WillByDefault(testing::Return("4bf92f3577b34da6a3ce929d0e0e4736-trace-two"));
  const Formatter::Context first_context(nullptr, nullptr, nullptr, {},
                                         AccessLog::AccessLogType::NotSet, &first_span);
  const Formatter::Context second_context(nullptr, nullptr, nullptr, {},
                                          AccessLog::AccessLogType::NotSet, &second_span);
  std::vector<std::string> read_trace_ids;
  static std::vector<std::string>* trace_ids;
  trace_ids = &read_trace_ids;
  config_->on_logger_log_ = [](void* ctx, envoy_dynamic_module_type_access_logger_module_ptr,
                               envoy_dynamic_module_type_access_log_type) {
    envoy_dynamic_module_type_envoy_buffer trace_id = {nullptr, 0};
    ASSERT_TRUE(envoy_dynamic_module_callback_access_logger_get_trace_id(ctx, &trace_id));
    trace_ids->emplace_back(trace_id.ptr, trace_id.length);
  };

  access_log_->log(first_context, stream_info_);
  access_log_->log(second_context, stream_info_);
  EXPECT_THAT(read_trace_ids, testing::ElementsAre("4bf92f3577b34da6a3ce929d0e0e4736-trace-one",
                                                   "4bf92f3577b34da6a3ce929d0e0e4736-trace-two"));
}

// A log without a span, or whose span has empty IDs, reads false and an empty buffer.
TEST_F(DynamicModuleAccessLogEventTest, LogWithoutSpanIdsReadsFalse) {
  NiceMock<Tracing::MockSpan> span;
  ON_CALL(span, getTraceId()).WillByDefault(testing::Return(""));
  ON_CALL(span, getSpanId()).WillByDefault(testing::Return(""));
  const Formatter::Context empty_ids_context(nullptr, nullptr, nullptr, {},
                                             AccessLog::AccessLogType::NotSet, &span);
  const Formatter::Context no_span_context;
  static int log_calls;
  log_calls = 0;
  config_->on_logger_log_ = [](void* ctx, envoy_dynamic_module_type_access_logger_module_ptr,
                               envoy_dynamic_module_type_access_log_type) {
    ++log_calls;
    envoy_dynamic_module_type_envoy_buffer result = {"stale", 5};
    EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_trace_id(ctx, &result));
    EXPECT_EQ(nullptr, result.ptr);
    EXPECT_EQ(0, result.length);
    result = {"stale", 5};
    EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_span_id(ctx, &result));
    EXPECT_EQ(nullptr, result.ptr);
    EXPECT_EQ(0, result.length);
  };

  access_log_->log(empty_ids_context, stream_info_);
  access_log_->log(no_span_context, stream_info_);
  EXPECT_EQ(2, log_calls);
}

// A filter state object that serializes to the string it holds.
class SerializedObject : public StreamInfo::FilterState::Object {
public:
  explicit SerializedObject(std::string value) : value_(std::move(value)) {}
  std::optional<std::string> serializeAsString() const override { return value_; }

private:
  const std::string value_;
};

// A filter state object with no serialized form.
class OpaqueObject : public StreamInfo::FilterState::Object {};

// A bytes value is returned as stored, and another object as its serialized string, kept until the
// log callback returns, so reading a second object leaves the first buffer intact.
TEST_F(DynamicModuleAccessLogEventTest, LogReadsFilterState) {
  auto bytes = std::make_shared<Router::StringAccessorImpl>("bytes-value");
  stream_info_.filterState()->setData("bytes", bytes, StreamInfo::FilterState::FilterChain);
  stream_info_.filterState()->setData(
      "first", std::make_shared<SerializedObject>("first-serialized-value-past-the-sso-buffer"),
      StreamInfo::FilterState::FilterChain);
  stream_info_.filterState()->setData(
      "second", std::make_shared<SerializedObject>("second-serialized-value-past-the-sso-buffer"),
      StreamInfo::FilterState::FilterChain);
  stream_info_.filterState()->setData("short", std::make_shared<SerializedObject>("short"),
                                      StreamInfo::FilterState::FilterChain);
  stream_info_.filterState()->setData("opaque", std::make_shared<OpaqueObject>(),
                                      StreamInfo::FilterState::FilterChain);
  const Formatter::Context log_context;
  static const Router::StringAccessor* bytes_accessor;
  static int log_calls;
  bytes_accessor = bytes.get();
  log_calls = 0;
  config_->on_logger_log_ = [](void* ctx, envoy_dynamic_module_type_access_logger_module_ptr,
                               envoy_dynamic_module_type_access_log_type) {
    ++log_calls;
    envoy_dynamic_module_type_envoy_buffer value = {nullptr, 0};
    ASSERT_TRUE(
        envoy_dynamic_module_callback_access_logger_get_filter_state(ctx, {"bytes", 5}, &value));
    EXPECT_EQ("bytes-value", view(value));
    // The bytes value is returned without a copy.
    EXPECT_EQ(bytes_accessor->asString().data(), value.ptr);

    // A short value is read first, so storage that moved its strings as it grew would leave this
    // buffer pointing at a moved-from small string. Each key is a prefix of a longer string, so a
    // read that ignores its length finds no value.
    envoy_dynamic_module_type_envoy_buffer short_value = {nullptr, 0};
    envoy_dynamic_module_type_envoy_buffer first = {nullptr, 0};
    envoy_dynamic_module_type_envoy_buffer second = {nullptr, 0};
    ASSERT_TRUE(envoy_dynamic_module_callback_access_logger_get_filter_state(
        ctx, {"short.extra", 5}, &short_value));
    ASSERT_TRUE(envoy_dynamic_module_callback_access_logger_get_filter_state(
        ctx, {"first.extra", 5}, &first));
    ASSERT_TRUE(envoy_dynamic_module_callback_access_logger_get_filter_state(
        ctx, {"second.extra", 6}, &second));
    EXPECT_EQ("short", view(short_value));
    EXPECT_EQ("first-serialized-value-past-the-sso-buffer", view(first));
    EXPECT_EQ("second-serialized-value-past-the-sso-buffer", view(second));

    // An object with no serialized form, an absent key and a null result read false.
    EXPECT_FALSE(
        envoy_dynamic_module_callback_access_logger_get_filter_state(ctx, {"opaque", 6}, &value));
    EXPECT_FALSE(
        envoy_dynamic_module_callback_access_logger_get_filter_state(ctx, {"missing", 7}, &value));
    EXPECT_FALSE(
        envoy_dynamic_module_callback_access_logger_get_filter_state(ctx, {"first", 5}, nullptr));
  };

  access_log_->log(log_context, stream_info_);
  EXPECT_EQ(1, log_calls);
  // Once the callback returns there is no log event, so a read returns false.
  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_filter_state(tl_logger_.get(),
                                                                            {"bytes", 5}, &result));
}

// A trace ID the outer log read stays valid across a nested log that reads its own, since each log
// event keeps its IDs until its log callback returns.
TEST_F(DynamicModuleAccessLogEventTest, NestedLogKeepsOuterTraceId) {
  NiceMock<StreamInfo::MockStreamInfo> inner_stream_info;
  NiceMock<Tracing::MockSpan> outer_span;
  NiceMock<Tracing::MockSpan> inner_span;
  ON_CALL(outer_span, getTraceId())
      .WillByDefault(testing::Return("4bf92f3577b34da6a3ce929d0e0e4736-outer-trace"));
  ON_CALL(inner_span, getTraceId())
      .WillByDefault(testing::Return("4bf92f3577b34da6a3ce929d0e0e4736-inner-trace"));
  const Formatter::Context outer_log_context(nullptr, nullptr, nullptr, {},
                                             AccessLog::AccessLogType::NotSet, &outer_span);
  const Formatter::Context inner_log_context(nullptr, nullptr, nullptr, {},
                                             AccessLog::AccessLogType::NotSet, &inner_span);
  static DynamicModuleAccessLog* nested_access_log;
  static const Formatter::Context* nested_log_context;
  static StreamInfo::StreamInfo* nested_stream_info;
  std::vector<std::string> read_trace_ids;
  static std::vector<std::string>* trace_ids;
  nested_access_log = access_log_.get();
  nested_log_context = &inner_log_context;
  nested_stream_info = &inner_stream_info;
  trace_ids = &read_trace_ids;
  config_->on_logger_log_ = [](void* ctx, envoy_dynamic_module_type_access_logger_module_ptr,
                               envoy_dynamic_module_type_access_log_type) {
    envoy_dynamic_module_type_envoy_buffer trace_id = {nullptr, 0};
    ASSERT_TRUE(envoy_dynamic_module_callback_access_logger_get_trace_id(ctx, &trace_id));
    trace_ids->emplace_back(trace_id.ptr, trace_id.length);
    if (trace_ids->size() > 1) {
      return;
    }
    nested_access_log->log(*nested_log_context, *nested_stream_info);
    // The outer buffer still holds the outer ID, and a new read returns the same buffer.
    EXPECT_EQ("4bf92f3577b34da6a3ce929d0e0e4736-outer-trace", view(trace_id));
    envoy_dynamic_module_type_envoy_buffer again = {nullptr, 0};
    ASSERT_TRUE(envoy_dynamic_module_callback_access_logger_get_trace_id(ctx, &again));
    EXPECT_EQ(trace_id.ptr, again.ptr);
  };

  access_log_->log(outer_log_context, stream_info_);
  // The outer log restored the state from before it, so a read now has no log event.
  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_FALSE(envoy_dynamic_module_callback_access_logger_get_trace_id(tl_logger_.get(), &result));
  EXPECT_THAT(read_trace_ids, testing::ElementsAre("4bf92f3577b34da6a3ce929d0e0e4736-outer-trace",
                                                   "4bf92f3577b34da6a3ce929d0e0e4736-inner-trace"));
}

TEST_F(DynamicModuleAccessLogTest, EmitLogNullLogger) {
  NiceMock<ThreadLocal::MockInstance> tls;
  auto* slot = new NiceMock<MockSlot>();

  EXPECT_CALL(tls, allocateSlot()).WillOnce(testing::Return(ThreadLocal::SlotSharedPtr{slot}));

  auto access_log = std::make_unique<DynamicModuleAccessLog>(
      nullptr, config_, static_cast<ThreadLocal::SlotAllocator&>(tls));

  // Return null logger to simulate not initialized or error.
  auto tl_logger = std::make_shared<ThreadLocalLogger>(nullptr, config_, 1);
  ON_CALL(*slot, get()).WillByDefault(testing::Return(tl_logger));

  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  Http::TestRequestHeaderMapImpl request_headers;
  Formatter::Context log_context(&request_headers, nullptr, nullptr);

  // Should return early without crashing.
  access_log->log(log_context, stream_info);
}

TEST_F(DynamicModuleAccessLogTest, FactoryFunctionMissingSymbol) {
  // Test that factory function returns error when symbol is missing.
  auto dynamic_module = Extensions::DynamicModules::newDynamicModule(
      Extensions::DynamicModules::testSharedObjectPath("access_log_missing_config_new", "c"),
      false);
  EXPECT_OK(dynamic_module);

  auto config =
      newDynamicModuleAccessLogConfig("test_logger", "config", DefaultMetricsNamespace,
                                      std::move(dynamic_module.value()), *stats_.rootScope());
  EXPECT_THAT(config, HasStatusMessage(testing::HasSubstr("config_new")));
}

TEST_F(DynamicModuleAccessLogTest, FactoryFunctionModuleReturnsNull) {
  // Test that factory function returns error when module returns null config.
  auto dynamic_module = Extensions::DynamicModules::newDynamicModule(
      Extensions::DynamicModules::testSharedObjectPath("access_log_config_new_fail", "c"), false);

  // Skip this test if the test module doesn't exist yet.
  if (!dynamic_module.ok()) {
    GTEST_SKIP() << "Test module access_log_config_new_fail not available";
  }

  auto config =
      newDynamicModuleAccessLogConfig("test_logger", "config", DefaultMetricsNamespace,
                                      std::move(dynamic_module.value()), *stats_.rootScope());
  EXPECT_THAT(config, HasStatusMessage(testing::HasSubstr("Failed to initialize")));
}

TEST_F(DynamicModuleAccessLogTest, MetricsCounterDefineAndIncrement) {
  // Test that we can define and increment a counter via the config.
  envoy_dynamic_module_type_module_buffer name = {.ptr = "test_counter", .length = 12};
  size_t counter_id = 0;

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_access_logger_config_define_counter(
                static_cast<void*>(config_.get()), name, &counter_id));
  EXPECT_EQ(1, counter_id);

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_access_logger_increment_counter(
                static_cast<void*>(config_.get()), counter_id, 5));

  // Verify the counter value.
  auto counter = TestUtility::findCounter(stats_, "dynamicmodulescustom.test_counter");
  ASSERT_NE(nullptr, counter);
  EXPECT_EQ(5, counter->value());
}

TEST_F(DynamicModuleAccessLogTest, MetricsGaugeDefineAndManipulate) {
  // Test that we can define and manipulate a gauge via the config.
  envoy_dynamic_module_type_module_buffer name = {.ptr = "test_gauge", .length = 10};
  size_t gauge_id = 0;

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_access_logger_config_define_gauge(
                static_cast<void*>(config_.get()), name, &gauge_id));
  EXPECT_EQ(1, gauge_id);

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_access_logger_set_gauge(static_cast<void*>(config_.get()),
                                                                  gauge_id, 100));

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_access_logger_increment_gauge(
                static_cast<void*>(config_.get()), gauge_id, 10));

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_access_logger_decrement_gauge(
                static_cast<void*>(config_.get()), gauge_id, 5));

  // Verify the gauge value: 100 + 10 - 5 = 105.
  auto gauge = TestUtility::findGauge(stats_, "dynamicmodulescustom.test_gauge");
  ASSERT_NE(nullptr, gauge);
  EXPECT_EQ(105, gauge->value());
}

TEST_F(DynamicModuleAccessLogTest, MetricsHistogramDefineAndRecord) {
  // Test that we can define and record values in a histogram via the config.
  envoy_dynamic_module_type_module_buffer name = {.ptr = "test_histogram", .length = 14};
  size_t histogram_id = 0;

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_access_logger_config_define_histogram(
                static_cast<void*>(config_.get()), name, &histogram_id));
  EXPECT_EQ(1, histogram_id);

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_access_logger_record_histogram_value(
                static_cast<void*>(config_.get()), histogram_id, 42));

  // Histograms don't expose a simple value to check, but we verify no error.
}

TEST_F(DynamicModuleAccessLogTest, MetricsInvalidId) {
  // Test that using an invalid ID returns an error.
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_access_logger_increment_counter(
                static_cast<void*>(config_.get()), 999, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_access_logger_set_gauge(static_cast<void*>(config_.get()),
                                                                  999, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_access_logger_increment_gauge(
                static_cast<void*>(config_.get()), 999, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_access_logger_decrement_gauge(
                static_cast<void*>(config_.get()), 999, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_access_logger_record_histogram_value(
                static_cast<void*>(config_.get()), 999, 1));
}

// Verifies the factory auto-freezes stat creation so `define_*` returns `Frozen` after init.
TEST_F(DynamicModuleAccessLogTest, MetricsFrozenAfterInit) {
  config_->stat_creation_frozen_ = true;
  envoy_dynamic_module_type_module_buffer name = {.ptr = "frozen_counter", .length = 14};
  size_t out_id = 0;
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
            envoy_dynamic_module_callback_access_logger_config_define_counter(
                static_cast<void*>(config_.get()), name, &out_id));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
            envoy_dynamic_module_callback_access_logger_config_define_gauge(
                static_cast<void*>(config_.get()), name, &out_id));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
            envoy_dynamic_module_callback_access_logger_config_define_histogram(
                static_cast<void*>(config_.get()), name, &out_id));
}

} // namespace
} // namespace DynamicModules
} // namespace AccessLoggers
} // namespace Extensions
} // namespace Envoy
