#include <memory>

#include "envoy/config/core/v3/grpc_service.pb.h"
#include "envoy/data/accesslog/v3/accesslog.pb.h"
#include "envoy/extensions/access_loggers/grpc/v3/als.pb.h"
#include "envoy/service/accesslog/v3/als.pb.h"

#include "source/common/buffer/zero_copy_input_stream_impl.h"
#include "source/common/grpc/typed_async_client.h"
#include "source/common/network/address_impl.h"
#include "source/common/protobuf/protobuf.h"
#include "source/extensions/access_loggers/common/grpc_access_logger.h"

#include "test/mocks/grpc/mocks.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/mocks/thread_local/mocks.h"

#include "gmock/gmock.h"
using testing::_;
using testing::Contains;
using testing::InSequence;
using testing::NiceMock;
using testing::Return;

#include "test/test_common/struct_matchers.h"

namespace Envoy {
namespace Extensions {
namespace AccessLoggers {
namespace GrpcCommon {
namespace {

constexpr std::chrono::milliseconds FlushInterval(10);
constexpr char MOCK_HTTP_LOG_FIELD_NAME[] = "http_log_entry";
constexpr char MOCK_TCP_LOG_FIELD_NAME[] = "tcp_log_entry";

const Protobuf::MethodDescriptor& mockMethodDescriptor() {
  // The mock logger doesn't have its own API, but we only care about the method descriptor so we
  // use the ALS protos.
  return *Protobuf::DescriptorPool::generated_pool()->FindMethodByName(
      "envoy.service.accesslog.v3.AccessLogService.StreamAccessLogs");
}

// We don't care about the actual log entries, as this logger just adds them to the proto, but we
// need to use a proto type because the ByteSizeLong() is used to determine the log size, so we use
// standard Struct and Empty protos.
class MockGrpcAccessLoggerImpl
    : public Common::GrpcAccessLogger<Protobuf::Struct, Protobuf::Empty, Protobuf::Struct,
                                      Protobuf::Struct>,
      public Grpc::AsyncRequestCallbacks<Protobuf::Struct> {
public:
  MockGrpcAccessLoggerImpl(
      const Grpc::RawAsyncClientSharedPtr& client,
      const envoy::extensions::access_loggers::grpc::v3::CommonGrpcAccessLogConfig& config,
      Event::Dispatcher& dispatcher, Stats::Scope& scope, std::string access_log_prefix,
      const Protobuf::MethodDescriptor& service_method, bool stream)
      : GrpcAccessLogger(config, dispatcher, scope, access_log_prefix,
                         createGrpcAccessLoggClient(stream, client, service_method, config)) {}

  std::unique_ptr<Common::GrpcAccessLogClient<Protobuf::Struct, Protobuf::Struct>>
  createGrpcAccessLoggClient(
      bool stream, const Grpc::RawAsyncClientSharedPtr& client,
      const Protobuf::MethodDescriptor& service_method,
      const envoy::extensions::access_loggers::grpc::v3::CommonGrpcAccessLogConfig& config) {
    if (stream) {
      return std::make_unique<
          Common::StreamingGrpcAccessLogClient<Protobuf::Struct, Protobuf::Struct>>(
          client, service_method, GrpcCommon::optionalRetryPolicy(config));
    }
    return std::make_unique<Common::UnaryGrpcAccessLogClient<Protobuf::Struct, Protobuf::Struct>>(
        client, service_method, GrpcCommon::optionalRetryPolicy(config),
        [this]() -> MockGrpcAccessLoggerImpl& { return *this; });
  }

  int numInits() const { return num_inits_; }

  int numClears() const { return num_clears_; }

  void onSuccess(Grpc::ResponsePtr<Protobuf::Struct>&&, Tracing::Span&) override {}
  void onCreateInitialMetadata(Http::RequestHeaderMap&) override {}

  void onFailure(Grpc::Status::GrpcStatus, const std::string&, Tracing::Span&) override {}

private:
  void mockAddEntry(const std::string& key) {
    if (!message_.fields().contains(key)) {
      Protobuf::Value default_value;
      default_value.set_number_value(0);
      message_.mutable_fields()->insert({key, default_value});
    }
    message_.mutable_fields()->at(key).set_number_value(message_.fields().at(key).number_value() +
                                                        1);
  }

  // Extensions::AccessLoggers::GrpcCommon::GrpcAccessLogger
  // For testing purposes, we don't really care how each of these virtual methods is implemented, as
  // it's up to each logger implementation. We test whether they were called in the regular flow of
  // logging or not. For example, we count how many entries were added, but don't add the log entry
  // itself to the message.
  void addEntry(Protobuf::Struct&& entry) override {
    (void)entry;
    mockAddEntry(MOCK_HTTP_LOG_FIELD_NAME);
  }

  void addEntry(Protobuf::Empty&& entry) override {
    (void)entry;
    mockAddEntry(MOCK_TCP_LOG_FIELD_NAME);
  }

  bool isEmpty() override { return message_.fields().empty(); }

  void initMessage() override { ++num_inits_; }

  void clearMessage() override {
    message_.Clear();
    num_clears_++;
  }

  uint32_t countLogEntries() const override {
    uint32_t count = 0;
    if (message_.fields().contains(MOCK_HTTP_LOG_FIELD_NAME)) {
      count += static_cast<uint32_t>(message_.fields().at(MOCK_HTTP_LOG_FIELD_NAME).number_value());
    }
    if (message_.fields().contains(MOCK_TCP_LOG_FIELD_NAME)) {
      count += static_cast<uint32_t>(message_.fields().at(MOCK_TCP_LOG_FIELD_NAME).number_value());
    }
    return count;
  }

  int num_inits_ = 0;
  int num_clears_ = 0;
};

class StreamingGrpcAccessLogTest : public testing::Test {
public:
  using MockAccessLogStream = Grpc::MockAsyncStream;
  using AccessLogCallbacks = Grpc::AsyncStreamCallbacks<Protobuf::Struct>;

  // We log a non empty entry (even though not used) so that we can trigger buffering mechanisms,
  // which are based on the entry size.
  Protobuf::Struct mockHttpEntry() {
    Protobuf::Struct entry;
    entry.mutable_fields()->insert({"test-key", Protobuf::Value()});
    return entry;
  }

  void initLogger(std::chrono::milliseconds buffer_flush_interval_msec, size_t buffer_size_bytes) {
    timer_ = new Event::MockTimer(&dispatcher_);
    EXPECT_CALL(*timer_, enableTimer(buffer_flush_interval_msec, _));
    config_.mutable_buffer_size_bytes()->set_value(buffer_size_bytes);
    config_.mutable_buffer_flush_interval()->set_nanos(
        std::chrono::duration_cast<std::chrono::nanoseconds>(buffer_flush_interval_msec).count());

    logger_ = std::make_unique<MockGrpcAccessLoggerImpl>(
        Grpc::RawAsyncClientPtr{async_client_}, config_, dispatcher_, *stats_store_.rootScope(),
        "mock_access_log_prefix.", mockMethodDescriptor(), true);
  }

  void expectStreamStart(MockAccessLogStream& stream, AccessLogCallbacks** callbacks_to_set) {
    EXPECT_CALL(*async_client_, startRaw(_, _, _, _))
        .WillOnce([&stream, callbacks_to_set](absl::string_view, absl::string_view,
                                              Grpc::RawAsyncStreamCallbacks& callbacks,
                                              const Http::AsyncClient::StreamOptions&) {
          *callbacks_to_set = dynamic_cast<AccessLogCallbacks*>(&callbacks);
          return &stream;
        });
  }

  void expectFlushedLogEntriesCount(MockAccessLogStream& stream, const std::string& key,
                                    int count) {
    EXPECT_CALL(stream, isAboveWriteBufferHighWatermark()).WillOnce(Return(false));
    EXPECT_CALL(stream, sendMessageRaw_(_, false))
        .WillOnce([key, count](Buffer::InstancePtr& request, bool) {
          Protobuf::Struct message;
          Buffer::ZeroCopyInputStreamImpl request_stream(std::move(request));
          EXPECT_TRUE(message.ParseFromZeroCopyStream(&request_stream));
          EXPECT_THAT(message.fields(), Contains(IsStructNumber(key, count)));
        });
  }

  Stats::IsolatedStoreImpl stats_store_;
  Event::MockTimer* timer_ = nullptr;
  Event::MockDispatcher dispatcher_;
  Grpc::MockAsyncClient* async_client_{new Grpc::MockAsyncClient};
  std::unique_ptr<MockGrpcAccessLoggerImpl> logger_;
  envoy::extensions::access_loggers::grpc::v3::CommonGrpcAccessLogConfig config_;
};

// Test basic stream logging flow.
TEST_F(StreamingGrpcAccessLogTest, BasicFlow) {
  initLogger(FlushInterval, 0);

  // Start a stream for the first log.
  MockAccessLogStream stream;
  AccessLogCallbacks* callbacks;
  expectStreamStart(stream, &callbacks);
  // Log an HTTP entry.
  expectFlushedLogEntriesCount(stream, MOCK_HTTP_LOG_FIELD_NAME, 1);
  logger_->log(mockHttpEntry());
  EXPECT_EQ(1, logger_->numInits());
  // Messages should be cleared after each flush.
  EXPECT_EQ(1, logger_->numClears());
  EXPECT_EQ(1,
            TestUtility::findCounter(stats_store_, "mock_access_log_prefix.logs_written")->value());

  // Log a TCP entry.
  expectFlushedLogEntriesCount(stream, MOCK_TCP_LOG_FIELD_NAME, 1);
  logger_->log(Protobuf::Empty());
  EXPECT_EQ(2, logger_->numClears());
  // TCP logging doesn't change the logs_written counter.
  EXPECT_EQ(1,
            TestUtility::findCounter(stats_store_, "mock_access_log_prefix.logs_written")->value());

  // Verify that sending an empty response message doesn't do anything bad.
  callbacks->onReceiveMessage(std::make_unique<Protobuf::Struct>());

  // Close the stream and make sure we make a new one.
  callbacks->onRemoteClose(Grpc::Status::Internal, "bad");

  expectStreamStart(stream, &callbacks);
  // Log an HTTP entry.
  expectFlushedLogEntriesCount(stream, MOCK_HTTP_LOG_FIELD_NAME, 1);
  logger_->log(mockHttpEntry());
  // Message should be initialized again.
  EXPECT_EQ(2, logger_->numInits());
  EXPECT_EQ(3, logger_->numClears());
  EXPECT_EQ(0,
            TestUtility::findCounter(stats_store_, "mock_access_log_prefix.logs_dropped")->value());
  EXPECT_EQ(2,
            TestUtility::findCounter(stats_store_, "mock_access_log_prefix.logs_written")->value());
  EXPECT_EQ(3, TestUtility::findCounter(stats_store_, "mock_access_log_prefix.grpc_entries_flushed")
                   ->value());
  EXPECT_EQ(
      0, TestUtility::findCounter(stats_store_, "mock_access_log_prefix.grpc_entries_flush_failed")
             ->value());
}

TEST_F(StreamingGrpcAccessLogTest, WatermarksOverrun) {
  InSequence s;
  initLogger(FlushInterval, 1);

  // Start a stream for the first log.
  MockAccessLogStream stream;
  AccessLogCallbacks* callbacks;
  expectStreamStart(stream, &callbacks);

  // Fail to flush, so the log stays buffered up.
  EXPECT_CALL(stream, isAboveWriteBufferHighWatermark()).WillOnce(Return(true));
  EXPECT_CALL(stream, sendMessageRaw_(_, false)).Times(0);
  logger_->log(mockHttpEntry());
  // No entry was logged so no clear expected.
  EXPECT_EQ(0, logger_->numClears());
  EXPECT_EQ(1,
            TestUtility::findCounter(stats_store_, "mock_access_log_prefix.logs_written")->value());
  EXPECT_EQ(0,
            TestUtility::findCounter(stats_store_, "mock_access_log_prefix.logs_dropped")->value());

  // Now canLogMore will fail, and the next log will be dropped.
  EXPECT_CALL(stream, isAboveWriteBufferHighWatermark()).WillOnce(Return(true));
  EXPECT_CALL(stream, sendMessageRaw_(_, _)).Times(0);
  logger_->log(mockHttpEntry());
  EXPECT_EQ(1, logger_->numInits());
  // Still no entry was logged so no clear expected.
  EXPECT_EQ(0, logger_->numClears());
  EXPECT_EQ(1,
            TestUtility::findCounter(stats_store_, "mock_access_log_prefix.logs_written")->value());
  EXPECT_EQ(1,
            TestUtility::findCounter(stats_store_, "mock_access_log_prefix.logs_dropped")->value());

  // Now allow the flush to happen. The stored log will get logged, and the next log will
  // succeed.
  EXPECT_CALL(stream, isAboveWriteBufferHighWatermark()).WillOnce(Return(false));
  EXPECT_CALL(stream, sendMessageRaw_(_, _));
  EXPECT_CALL(stream, isAboveWriteBufferHighWatermark()).WillOnce(Return(false));
  EXPECT_CALL(stream, sendMessageRaw_(_, _));
  logger_->log(mockHttpEntry());
  // Now both entries were logged separately so we expect 2 clears.
  EXPECT_EQ(2, logger_->numClears());
  EXPECT_EQ(2,
            TestUtility::findCounter(stats_store_, "mock_access_log_prefix.logs_written")->value());
  EXPECT_EQ(1,
            TestUtility::findCounter(stats_store_, "mock_access_log_prefix.logs_dropped")->value());
  // The buffered entry failed to flush twice (two above-watermark attempts), then succeeded twice
  // (once for the stored entry, once for the new entry).
  EXPECT_EQ(2, TestUtility::findCounter(stats_store_, "mock_access_log_prefix.grpc_entries_flushed")
                   ->value());
  EXPECT_EQ(
      2, TestUtility::findCounter(stats_store_, "mock_access_log_prefix.grpc_entries_flush_failed")
             ->value());
}

// Test that stream failure is handled correctly.
TEST_F(StreamingGrpcAccessLogTest, StreamFailure) {
  initLogger(FlushInterval, 0);

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _))
      .WillOnce([](absl::string_view, absl::string_view, Grpc::RawAsyncStreamCallbacks& callbacks,
                   const Http::AsyncClient::StreamOptions& options) {
        EXPECT_FALSE(options.retry_policy.has_value());
        callbacks.onRemoteClose(Grpc::Status::Internal, "bad");
        return nullptr;
      });
  logger_->log(mockHttpEntry());
  EXPECT_EQ(1, logger_->numInits());
  EXPECT_EQ(0, TestUtility::findCounter(stats_store_, "mock_access_log_prefix.grpc_entries_flushed")
                   ->value());
  EXPECT_EQ(
      1, TestUtility::findCounter(stats_store_, "mock_access_log_prefix.grpc_entries_flush_failed")
             ->value());
}

TEST_F(StreamingGrpcAccessLogTest, StreamFailureAndRetry) {
  config_.mutable_grpc_stream_retry_policy()->mutable_num_retries()->set_value(2);
  config_.mutable_grpc_stream_retry_policy()
      ->mutable_retry_back_off()
      ->mutable_base_interval()
      ->set_seconds(1);
  initLogger(FlushInterval, 1);

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _))
      .WillOnce([](absl::string_view, absl::string_view, Grpc::RawAsyncStreamCallbacks&,
                   const Http::AsyncClient::StreamOptions& options) -> Grpc::RawAsyncStream* {
        EXPECT_TRUE(options.retry_policy.has_value());
        EXPECT_TRUE(options.retry_policy.value().has_num_retries());
        EXPECT_EQ(PROTOBUF_GET_WRAPPED_REQUIRED(options.retry_policy.value(), num_retries), 2);
        return nullptr;
      });
  logger_->log(mockHttpEntry());
}

// Test that log entries are batched.
TEST_F(StreamingGrpcAccessLogTest, Batching) {
  // The approximate log size for buffering is calculated based on each entry's byte size.
  const int max_buffer_size = 3 * mockHttpEntry().ByteSizeLong();
  initLogger(FlushInterval, max_buffer_size);

  MockAccessLogStream stream;
  AccessLogCallbacks* callbacks;
  expectStreamStart(stream, &callbacks);

  expectFlushedLogEntriesCount(stream, MOCK_HTTP_LOG_FIELD_NAME, 3);
  logger_->log(mockHttpEntry());
  logger_->log(mockHttpEntry());
  logger_->log(mockHttpEntry());
  EXPECT_EQ(1, logger_->numInits());
  // The entries were batched and logged together so we expect a single clear.
  EXPECT_EQ(1, logger_->numClears());

  // Logging an entry that's bigger than the buffer size should trigger another flush.
  expectFlushedLogEntriesCount(stream, MOCK_HTTP_LOG_FIELD_NAME, 1);
  Protobuf::Struct big_entry = mockHttpEntry();
  const std::string big_key(max_buffer_size, 'a');
  big_entry.mutable_fields()->insert({big_key, Protobuf::Value()});
  logger_->log(std::move(big_entry));
  EXPECT_EQ(2, logger_->numClears());
}

// Test that log entries are flushed periodically.
TEST_F(StreamingGrpcAccessLogTest, Flushing) {
  initLogger(FlushInterval, 100);

  // Nothing to do yet.
  EXPECT_CALL(*timer_, enableTimer(FlushInterval, _));
  timer_->invokeCallback();

  // Not enough data yet to trigger flush on batch size.
  logger_->log(mockHttpEntry());

  MockAccessLogStream stream;
  AccessLogCallbacks* callbacks;
  expectStreamStart(stream, &callbacks);
  expectFlushedLogEntriesCount(stream, MOCK_HTTP_LOG_FIELD_NAME, 1);
  EXPECT_CALL(*timer_, enableTimer(FlushInterval, _));
  timer_->invokeCallback();
  EXPECT_EQ(1, logger_->numInits());

  // Flush on empty message does nothing.
  EXPECT_CALL(*timer_, enableTimer(FlushInterval, _));
  timer_->invokeCallback();
}

// Test that grpc_entries_flushed counts individual entries across batches.
TEST_F(StreamingGrpcAccessLogTest, GrpcEntriesFlushedCounter) {
  // Buffer large enough to hold 3 entries before flushing.
  const int max_buffer_size = 3 * mockHttpEntry().ByteSizeLong();
  initLogger(FlushInterval, max_buffer_size);

  MockAccessLogStream stream;
  AccessLogCallbacks* callbacks;
  expectStreamStart(stream, &callbacks);

  // Batch 3 HTTP entries, expect them flushed together.
  expectFlushedLogEntriesCount(stream, MOCK_HTTP_LOG_FIELD_NAME, 3);
  logger_->log(mockHttpEntry());
  logger_->log(mockHttpEntry());
  logger_->log(mockHttpEntry());
  EXPECT_EQ(3, TestUtility::findCounter(stats_store_, "mock_access_log_prefix.grpc_entries_flushed")
                   ->value());
  EXPECT_EQ(
      0, TestUtility::findCounter(stats_store_, "mock_access_log_prefix.grpc_entries_flush_failed")
             ->value());

  // One more entry flushed individually.
  expectFlushedLogEntriesCount(stream, MOCK_HTTP_LOG_FIELD_NAME, 1);
  Protobuf::Struct big_entry = mockHttpEntry();
  const std::string big_key(max_buffer_size, 'a');
  big_entry.mutable_fields()->insert({big_key, Protobuf::Value()});
  logger_->log(std::move(big_entry));
  EXPECT_EQ(4, TestUtility::findCounter(stats_store_, "mock_access_log_prefix.grpc_entries_flushed")
                   ->value());
}

// Test that grpc_entries_flush_failed counts entries when stream creation fails.
TEST_F(StreamingGrpcAccessLogTest, GrpcEntriesFlushFailedOnStreamCreationFailure) {
  initLogger(FlushInterval, 0);

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _))
      .WillOnce([](absl::string_view, absl::string_view, Grpc::RawAsyncStreamCallbacks& callbacks,
                   const Http::AsyncClient::StreamOptions&) {
        callbacks.onRemoteClose(Grpc::Status::Internal, "bad");
        return nullptr;
      });
  logger_->log(mockHttpEntry());
  EXPECT_EQ(0, TestUtility::findCounter(stats_store_, "mock_access_log_prefix.grpc_entries_flushed")
                   ->value());
  EXPECT_EQ(
      1, TestUtility::findCounter(stats_store_, "mock_access_log_prefix.grpc_entries_flush_failed")
             ->value());
}

class StreamingGrpcAccessLogClientTest : public testing::Test {
public:
  StreamingGrpcAccessLogClientTest() {
    client_ =
        std::make_unique<Common::StreamingGrpcAccessLogClient<Protobuf::Struct, Protobuf::Struct>>(
            Grpc::RawAsyncClientSharedPtr{async_client_}, mockMethodDescriptor(), std::nullopt);
  }

  Grpc::MockAsyncClient* async_client_{new Grpc::MockAsyncClient()};
  std::unique_ptr<Common::StreamingGrpcAccessLogClient<Protobuf::Struct, Protobuf::Struct>> client_;
};

TEST_F(StreamingGrpcAccessLogClientTest, ReturnsFalseOnStreamCreationFailure) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _))
      .WillOnce([](absl::string_view, absl::string_view, Grpc::RawAsyncStreamCallbacks& callbacks,
                   const Http::AsyncClient::StreamOptions&) {
        callbacks.onRemoteClose(Grpc::Status::Internal, "bad");
        return nullptr;
      });
  EXPECT_FALSE(client_->log(Protobuf::Struct{}));
}

class UnaryGrpcAccessLogTest : public testing::Test {
public:
  using MockAccessLogStream = Grpc::MockAsyncStream;
  using AccessLogCallbacks = Grpc::AsyncRequestCallbacks<Protobuf::Struct>;

  // We log a non empty entry (even though not used) so that we can trigger buffering mechanisms,
  // which are based on the entry size.
  Protobuf::Struct mockHttpEntry() {
    Protobuf::Struct entry;
    entry.mutable_fields()->insert({"test-key", Protobuf::Value()});
    return entry;
  }

  void initLogger(std::chrono::milliseconds buffer_flush_interval_msec, size_t buffer_size_bytes) {
    timer_ = new Event::MockTimer(&dispatcher_);
    EXPECT_CALL(*timer_, enableTimer(buffer_flush_interval_msec, _));
    config_.mutable_buffer_size_bytes()->set_value(buffer_size_bytes);
    config_.mutable_buffer_flush_interval()->set_nanos(
        std::chrono::duration_cast<std::chrono::nanoseconds>(buffer_flush_interval_msec).count());

    logger_ = std::make_unique<MockGrpcAccessLoggerImpl>(
        Grpc::RawAsyncClientPtr{async_client_}, config_, dispatcher_, *stats_store_.rootScope(),
        "mock_access_log_prefix.", mockMethodDescriptor(), false);
  }

  void expectFlushedLogEntriesCount(const std::string& key, int count) {
    EXPECT_CALL(*async_client_, sendRaw(_, _, _, _, _, _))
        .WillOnce([key, count](absl::string_view, absl::string_view, Buffer::InstancePtr&& request,
                               Grpc::RawAsyncRequestCallbacks&, Tracing::Span&,
                               const Http::AsyncClient::RequestOptions&) {
          Protobuf::Struct message;
          Buffer::ZeroCopyInputStreamImpl request_stream(std::move(request));
          EXPECT_TRUE(message.ParseFromZeroCopyStream(&request_stream));
          EXPECT_THAT(message.fields(), Contains(IsStructNumber(key, count)));
          return nullptr; // We don't care about the returned request.
        });
  }

  Stats::IsolatedStoreImpl stats_store_;
  Event::MockTimer* timer_ = nullptr;
  Event::MockDispatcher dispatcher_;
  Grpc::MockAsyncClient* async_client_{new Grpc::MockAsyncClient};
  std::unique_ptr<MockGrpcAccessLoggerImpl> logger_;
  envoy::extensions::access_loggers::grpc::v3::CommonGrpcAccessLogConfig config_;
};

// Test basic stream logging flow.
TEST_F(UnaryGrpcAccessLogTest, BasicFlow) {
  initLogger(FlushInterval, 0);
  // Log an HTTP entry.
  expectFlushedLogEntriesCount(MOCK_HTTP_LOG_FIELD_NAME, 1);
  logger_->log(mockHttpEntry());
  // Message should be initialized and cleared every time a request is sent.
  EXPECT_EQ(1, logger_->numInits());
  EXPECT_EQ(1, logger_->numClears());
  EXPECT_EQ(1,
            TestUtility::findCounter(stats_store_, "mock_access_log_prefix.logs_written")->value());

  // Log a TCP entry.
  expectFlushedLogEntriesCount(MOCK_TCP_LOG_FIELD_NAME, 1);
  logger_->log(Protobuf::Empty());
  // Message should be initialized and cleared every time a request is sent.
  EXPECT_EQ(2, logger_->numInits());
  EXPECT_EQ(2, logger_->numClears());
  // TCP logging doesn't change the logs_written counter.
  EXPECT_EQ(1,
            TestUtility::findCounter(stats_store_, "mock_access_log_prefix.logs_written")->value());
  // No dropped logs expected.
  EXPECT_EQ(0,
            TestUtility::findCounter(stats_store_, "mock_access_log_prefix.logs_dropped")->value());
}

TEST_F(UnaryGrpcAccessLogTest, FailureAndRetry) {
  config_.mutable_grpc_stream_retry_policy()->mutable_num_retries()->set_value(2);
  config_.mutable_grpc_stream_retry_policy()
      ->mutable_retry_back_off()
      ->mutable_base_interval()
      ->set_seconds(1);
  initLogger(FlushInterval, 1);
  EXPECT_CALL(*async_client_, sendRaw(_, _, _, _, _, _))
      .WillOnce([](absl::string_view, absl::string_view, Buffer::InstancePtr&&,
                   Grpc::RawAsyncRequestCallbacks&, Tracing::Span&,
                   const Http::AsyncClient::RequestOptions& options) -> Grpc::AsyncRequest* {
        EXPECT_TRUE(options.retry_policy.has_value());
        EXPECT_TRUE(options.retry_policy.value().has_num_retries());
        EXPECT_EQ(PROTOBUF_GET_WRAPPED_REQUIRED(options.retry_policy.value(), num_retries), 2);
        return nullptr;
      });
  logger_->log(mockHttpEntry());
}

// Test that log entries are batched.
TEST_F(UnaryGrpcAccessLogTest, Batching) {
  // The approximate log size for buffering is calculated based on each entry's byte size.
  const int max_buffer_size = 3 * mockHttpEntry().ByteSizeLong();
  initLogger(FlushInterval, max_buffer_size);

  expectFlushedLogEntriesCount(MOCK_HTTP_LOG_FIELD_NAME, 3);
  logger_->log(mockHttpEntry());
  logger_->log(mockHttpEntry());
  logger_->log(mockHttpEntry());
  // The entries were batched and logged together so we expect a single init and clear.
  EXPECT_EQ(1, logger_->numInits());
  EXPECT_EQ(1, logger_->numClears());

  // Logging an entry that's bigger than the buffer size should trigger another flush.
  expectFlushedLogEntriesCount(MOCK_HTTP_LOG_FIELD_NAME, 1);
  Protobuf::Struct big_entry = mockHttpEntry();
  const std::string big_key(max_buffer_size, 'a');
  big_entry.mutable_fields()->insert({big_key, Protobuf::Value()});
  logger_->log(std::move(big_entry));
  EXPECT_EQ(2, logger_->numClears());
}

// Test that log entries are flushed periodically.
TEST_F(UnaryGrpcAccessLogTest, Flushing) {
  initLogger(FlushInterval, 100);

  // Nothing to do yet.
  EXPECT_CALL(*timer_, enableTimer(FlushInterval, _));
  timer_->invokeCallback();

  // Not enough data yet to trigger flush on batch size.
  logger_->log(mockHttpEntry());

  expectFlushedLogEntriesCount(MOCK_HTTP_LOG_FIELD_NAME, 1);
  EXPECT_CALL(*timer_, enableTimer(FlushInterval, _));
  timer_->invokeCallback();
  EXPECT_EQ(1, logger_->numInits());

  // Flush on empty message does nothing.
  EXPECT_CALL(*timer_, enableTimer(FlushInterval, _));
  timer_->invokeCallback();
}

TEST_F(UnaryGrpcAccessLogTest, ExplicitBufferConfigConstructor) {
  constexpr std::chrono::milliseconds CustomFlushInterval(250);
  const Protobuf::Struct entry = mockHttpEntry();
  const uint64_t custom_buffer_size = entry.ByteSizeLong() + 1;

  timer_ = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*timer_, enableTimer(CustomFlushInterval, _));

  // Verify the explicit (buffer_flush_interval, max_buffer_size_bytes) constructor overload
  // honors the provided values directly.
  class DirectExplicitBufferLogger
      : public Common::GrpcAccessLogger<Protobuf::Struct, Protobuf::Empty, Protobuf::Struct,
                                        Protobuf::Struct>,
        public Grpc::AsyncRequestCallbacks<Protobuf::Struct> {
  public:
    DirectExplicitBufferLogger(std::chrono::milliseconds flush_interval, uint64_t buffer_size_bytes,
                               const Grpc::RawAsyncClientSharedPtr& client,
                               Event::Dispatcher& dispatcher, Stats::Scope& scope)
        : GrpcAccessLogger(
              flush_interval, buffer_size_bytes, dispatcher, scope, std::nullopt,
              std::make_unique<
                  Common::UnaryGrpcAccessLogClient<Protobuf::Struct, Protobuf::Struct>>(
                  client, mockMethodDescriptor(), std::nullopt,
                  [this]() -> DirectExplicitBufferLogger& { return *this; })) {}

    void onSuccess(Grpc::ResponsePtr<Protobuf::Struct>&&, Tracing::Span&) override {}
    void onCreateInitialMetadata(Http::RequestHeaderMap&) override {}
    void onFailure(Grpc::Status::GrpcStatus, const std::string&, Tracing::Span&) override {}

  private:
    void addEntry(Protobuf::Struct&&) override {
      auto& fields = *message_.mutable_fields();
      fields[MOCK_HTTP_LOG_FIELD_NAME].set_number_value(
          fields[MOCK_HTTP_LOG_FIELD_NAME].number_value() + 1);
    }
    void addEntry(Protobuf::Empty&&) override {}
    bool isEmpty() override { return message_.fields().empty(); }
    void initMessage() override {}
    uint32_t countLogEntries() const override {
      return static_cast<uint32_t>(message_.fields().at(MOCK_HTTP_LOG_FIELD_NAME).number_value());
    }
  };

  DirectExplicitBufferLogger logger(CustomFlushInterval, custom_buffer_size,
                                    Grpc::RawAsyncClientPtr{async_client_}, dispatcher_,
                                    *stats_store_.rootScope());

  // First entry fits under custom_buffer_size, so it is buffered without flushing.
  logger.log(mockHttpEntry());

  // Second entry crosses custom_buffer_size and flushes both entries together.
  expectFlushedLogEntriesCount(MOCK_HTTP_LOG_FIELD_NAME, 2);
  logger.log(mockHttpEntry());
}

class UnaryGrpcAccessLogClientTest : public testing::Test {
public:
  class NoopCallbacks : public Grpc::AsyncRequestCallbacks<Protobuf::Struct> {
  public:
    void onCreateInitialMetadata(Http::RequestHeaderMap&) override {}
    void onSuccess(Grpc::ResponsePtr<Protobuf::Struct>&&, Tracing::Span&) override {}
    void onFailure(Grpc::Status::GrpcStatus, const std::string&, Tracing::Span&) override {}
  };

  Grpc::MockAsyncClient* async_client_{new Grpc::MockAsyncClient()};
  NoopCallbacks callbacks_;
};

TEST_F(UnaryGrpcAccessLogClientTest, TimeoutUnsetByDefault) {
  Common::UnaryGrpcAccessLogClient<Protobuf::Struct, Protobuf::Struct> client(
      Grpc::RawAsyncClientSharedPtr{async_client_}, mockMethodDescriptor(), std::nullopt,
      [this]() -> NoopCallbacks& { return callbacks_; });

  EXPECT_CALL(*async_client_, sendRaw(_, _, _, _, _, _))
      .WillOnce([](absl::string_view, absl::string_view, Buffer::InstancePtr&&,
                   Grpc::RawAsyncRequestCallbacks&, Tracing::Span&,
                   const Http::AsyncClient::RequestOptions& options) {
        EXPECT_FALSE(options.timeout.has_value());
        return nullptr;
      });
  EXPECT_TRUE(client.log(Protobuf::Struct{}));
}

TEST_F(UnaryGrpcAccessLogClientTest, TimeoutSetWhenConfigured) {
  Common::UnaryGrpcAccessLogClient<Protobuf::Struct, Protobuf::Struct> client(
      Grpc::RawAsyncClientSharedPtr{async_client_}, mockMethodDescriptor(), std::nullopt,
      [this]() -> NoopCallbacks& { return callbacks_; }, std::chrono::milliseconds(5000));

  EXPECT_CALL(*async_client_, sendRaw(_, _, _, _, _, _))
      .WillOnce([](absl::string_view, absl::string_view, Buffer::InstancePtr&&,
                   Grpc::RawAsyncRequestCallbacks&, Tracing::Span&,
                   const Http::AsyncClient::RequestOptions& options) {
        EXPECT_TRUE(options.timeout.has_value());
        EXPECT_EQ(std::chrono::milliseconds(5000), options.timeout.value());
        return nullptr;
      });
  EXPECT_TRUE(client.log(Protobuf::Struct{}));
}

TEST_F(UnaryGrpcAccessLogClientTest, TimeoutAndRetryPolicyCombined) {
  envoy::config::core::v3::RetryPolicy retry_policy;
  retry_policy.mutable_num_retries()->set_value(3);
  retry_policy.mutable_retry_back_off()->mutable_base_interval()->set_seconds(1);

  Common::UnaryGrpcAccessLogClient<Protobuf::Struct, Protobuf::Struct> client(
      Grpc::RawAsyncClientSharedPtr{async_client_}, mockMethodDescriptor(), retry_policy,
      [this]() -> NoopCallbacks& { return callbacks_; }, std::chrono::milliseconds(2500));

  EXPECT_CALL(*async_client_, sendRaw(_, _, _, _, _, _))
      .WillOnce([](absl::string_view, absl::string_view, Buffer::InstancePtr&&,
                   Grpc::RawAsyncRequestCallbacks&, Tracing::Span&,
                   const Http::AsyncClient::RequestOptions& options) {
        EXPECT_TRUE(options.timeout.has_value());
        EXPECT_EQ(std::chrono::milliseconds(2500), options.timeout.value());
        EXPECT_TRUE(options.retry_policy.has_value());
        EXPECT_EQ(3, PROTOBUF_GET_WRAPPED_REQUIRED(options.retry_policy.value(), num_retries));
        EXPECT_TRUE(options.buffer_body_for_retry);
        return nullptr;
      });
  EXPECT_TRUE(client.log(Protobuf::Struct{}));
}

class MockGrpcAccessLoggerCache
    : public Common::GrpcAccessLoggerCache<
          MockGrpcAccessLoggerImpl,
          envoy::extensions::access_loggers::grpc::v3::CommonGrpcAccessLogConfig> {
public:
  MockGrpcAccessLoggerCache(Grpc::AsyncClientManager& async_client_manager, Stats::Scope& scope,
                            ThreadLocal::SlotAllocator& tls)
      : GrpcAccessLoggerCache(async_client_manager, scope, tls) {}

private:
  // Common::GrpcAccessLoggerCache
  MockGrpcAccessLoggerImpl::SharedPtr
  createLogger(const envoy::extensions::access_loggers::grpc::v3::CommonGrpcAccessLogConfig& config,
               Event::Dispatcher& dispatcher) override {
    auto client = THROW_OR_RETURN_VALUE(
        async_client_manager_.factoryForGrpcService(config.grpc_service(), scope_, true)
            .value()
            ->createUncachedRawAsyncClient(),
        Grpc::RawAsyncClientPtr);
    return std::make_shared<MockGrpcAccessLoggerImpl>(std::move(client), config, dispatcher, scope_,
                                                      "mock_access_log_prefix.",
                                                      mockMethodDescriptor(), true);
  }
};

class GrpcAccessLoggerCacheTest : public testing::Test {
public:
  GrpcAccessLoggerCacheTest() : logger_cache_(async_client_manager_, *scope_.rootScope(), tls_) {}

  void expectClientCreation() {
    factory_ = new Grpc::MockAsyncClientFactory;
    async_client_ = new Grpc::MockAsyncClient;
    EXPECT_CALL(async_client_manager_, factoryForGrpcService(_, _, true))
        .WillOnce([this](const envoy::config::core::v3::GrpcService&, Stats::Scope&, bool) {
          EXPECT_CALL(*factory_, createUncachedRawAsyncClient()).WillOnce([this] {
            return Grpc::RawAsyncClientPtr{async_client_};
          });
          return Grpc::AsyncClientFactoryPtr{factory_};
        });
  }

  NiceMock<ThreadLocal::MockInstance> tls_;
  Grpc::MockAsyncClientManager async_client_manager_;
  Grpc::MockAsyncClient* async_client_ = nullptr;
  Grpc::MockAsyncClientFactory* factory_ = nullptr;
  NiceMock<Stats::MockIsolatedStatsStore> scope_;
  MockGrpcAccessLoggerCache logger_cache_;
};

TEST_F(GrpcAccessLoggerCacheTest, Deduplication) {
  envoy::extensions::access_loggers::grpc::v3::CommonGrpcAccessLogConfig config;
  config.set_log_name("log-1");
  config.mutable_grpc_service()->mutable_envoy_grpc()->set_cluster_name("cluster-1");

  expectClientCreation();
  MockGrpcAccessLoggerImpl::SharedPtr logger1 =
      logger_cache_.getOrCreateLogger(config, Common::GrpcAccessLoggerType::HTTP);
  EXPECT_EQ(logger1, logger_cache_.getOrCreateLogger(config, Common::GrpcAccessLoggerType::HTTP));

  // Do not deduplicate different types of logger
  expectClientCreation();
  EXPECT_NE(logger1, logger_cache_.getOrCreateLogger(config, Common::GrpcAccessLoggerType::TCP));

  // Changing log name leads to another logger.
  config.set_log_name("log-2");
  expectClientCreation();
  EXPECT_NE(logger1, logger_cache_.getOrCreateLogger(config, Common::GrpcAccessLoggerType::HTTP));

  config.set_log_name("log-1");
  EXPECT_EQ(logger1, logger_cache_.getOrCreateLogger(config, Common::GrpcAccessLoggerType::HTTP));

  // Changing cluster name leads to another logger.
  config.mutable_grpc_service()->mutable_envoy_grpc()->set_cluster_name("cluster-2");
  expectClientCreation();
  EXPECT_NE(logger1, logger_cache_.getOrCreateLogger(config, Common::GrpcAccessLoggerType::HTTP));
}

} // namespace
} // namespace GrpcCommon
} // namespace AccessLoggers
} // namespace Extensions
} // namespace Envoy
