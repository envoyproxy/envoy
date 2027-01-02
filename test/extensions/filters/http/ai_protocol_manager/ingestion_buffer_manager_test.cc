#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "source/common/buffer/buffer_impl.h"
#include "source/common/coroutine/dispatcher_executor.h"
#include "source/common/coroutine/launch.h"
#include "source/extensions/filters/http/ai_protocol_manager/external_buffer.h"
#include "source/extensions/filters/http/ai_protocol_manager/external_buffer_impl.h"
#include "source/extensions/filters/http/ai_protocol_manager/ingestion_buffer_manager.h"
#include "source/extensions/filters/http/ai_protocol_manager/payload_reader.h"

#include "test/extensions/filters/http/ai_protocol_manager/fake_bridge.h"
#include "test/mocks/event/mocks.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::NiceMock;

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {
namespace {

using ::Envoy::StatusHelpers::IsOk;

// An ExternalBuffer that completes writes and reads asynchronously via dispatcher.post() and
// asserts the single-writer contract.
class PostingExternalBuffer : public ExternalBuffer {
public:
  explicit PostingExternalBuffer(Event::Dispatcher& dispatcher) : dispatcher_(dispatcher) {}
  ~PostingExternalBuffer() override { *alive_ = false; }

  void write(Buffer::InstancePtr data, bool end_stream, WriteCallback cb) override {
    EXPECT_FALSE(write_active_);
    write_active_ = true;
    ++write_calls_;
    write_sizes_.push_back(data->length());
    write_end_streams_.push_back(end_stream);
    dispatcher_.post([this, alive = alive_, data = std::move(data), cb = std::move(cb)]() mutable {
      if (!*alive) {
        return;
      }
      data_.move(*data);
      write_active_ = false;
      cb(ExternalBufferStatus::Ok);
    });
  }

  void read(uint64_t offset, uint64_t length, ReadCallback cb) override {
    auto out = std::make_unique<Buffer::OwnedImpl>();
    if (length > 0) {
      Buffer::ReservationSingleSlice reservation = out->reserveSingleSlice(length);
      data_.copyOut(
          offset, std::span<std::byte>(static_cast<std::byte*>(reservation.slice().mem_), length));
      reservation.commit(length);
    }
    dispatcher_.post([alive = alive_, out = std::move(out), cb = std::move(cb)]() mutable {
      if (!*alive) {
        return;
      }
      cb(ExternalBufferStatus::Ok, std::move(out));
    });
  }

  uint64_t length() const override { return data_.length(); }

  int write_calls_{0};
  std::vector<uint64_t> write_sizes_;
  std::vector<bool> write_end_streams_;

private:
  Event::Dispatcher& dispatcher_;
  Buffer::OwnedImpl data_;
  bool write_active_{false};
  std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

class PostingExternalBufferFactory : public ExternalBufferFactory {
public:
  using ExternalBufferFactory::createBuffer;
  ExternalBufferPtr createBuffer(Event::Dispatcher& dispatcher) override {
    auto buffer = std::make_unique<PostingExternalBuffer>(dispatcher);
    last_ = buffer.get();
    ++create_calls_;
    return buffer;
  }

  PostingExternalBuffer* last_{nullptr};
  int create_calls_{0};
};

// An ExternalBuffer whose writes asynchronously fail via dispatcher.post().
class WriteFailingExternalBuffer : public ExternalBuffer {
public:
  explicit WriteFailingExternalBuffer(Event::Dispatcher& dispatcher) : dispatcher_(dispatcher) {}
  ~WriteFailingExternalBuffer() override { *alive_ = false; }

  void write(Buffer::InstancePtr, bool, WriteCallback cb) override {
    dispatcher_.post([alive = alive_, cb = std::move(cb)]() mutable {
      if (*alive) {
        cb(ExternalBufferStatus::Error);
      }
    });
  }

  void read(uint64_t, uint64_t, ReadCallback cb) override {
    cb(ExternalBufferStatus::Error, nullptr);
  }

  uint64_t length() const override { return 0; }

private:
  Event::Dispatcher& dispatcher_;
  std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

class WriteFailingExternalBufferFactory : public ExternalBufferFactory {
public:
  using ExternalBufferFactory::createBuffer;
  ExternalBufferPtr createBuffer(Event::Dispatcher& dispatcher) override {
    return std::make_unique<WriteFailingExternalBuffer>(dispatcher);
  }
};

class IngestionBufferManagerTest : public testing::Test {
public:
  IngestionBufferManagerTest() {
    ON_CALL(dispatcher_, post(testing::_)).WillByDefault([this](Event::PostCb cb) {
      posted_.push_back(std::move(cb));
    });
    resetManager(factory_);
  }

  ~IngestionBufferManagerTest() override {
    manager_.reset();
    drain();
  }

  IngestionBufferManagerPtr makeManager(ExternalBufferFactory& factory) {
    bridges_.push_back(std::make_unique<FakeBridge>(dispatcher_, bridge_buffer_limit_));
    bridge_ = bridges_.back().get();
    return std::make_unique<IngestionBufferManager>(manager_config_, factory, *bridge_);
  }

  void resetManager(ExternalBufferFactory& factory) {
    manager_.reset();
    drain();
    exported_reader_.reset();
    manager_ = makeManager(factory);
  }

  // Exports `manager_` (retaining the reader on the fixture so the backing ExternalBuffer stays
  // alive for post-flush assertions) and reads the entire payload back.
  std::string exportAndReadAll() {
    exported_reader_ = IngestionBufferManager::exportPayloadReader(std::move(manager_));
    return readAll(*exported_reader_);
  }

  std::string readAll(PayloadReader& reader) {
    absl::StatusOr<Buffer::InstancePtr> chunk_or = absl::UnknownError("pending");
    auto handle = Coroutine::launch(
        reader.readChunk(0, reader.length()), executor_,
        [&chunk_or](absl::StatusOr<Buffer::InstancePtr> res) { chunk_or = std::move(res); },
        Coroutine::StartMode::Inline);
    drain();
    EXPECT_THAT(chunk_or.status(), IsOk());
    if (!chunk_or.ok() || *chunk_or == nullptr) {
      return {};
    }
    return (*chunk_or)->toString();
  }

  void drain() {
    while (!posted_.empty()) {
      Event::PostCb cb = std::move(posted_.front());
      posted_.pop_front();
      cb();
    }
  }

  NiceMock<Event::MockDispatcher> dispatcher_;
  std::deque<Event::PostCb> posted_;
  // Offload from the first byte unless a test opts into the in-memory tier before resetManager().
  IngestionBufferManager::Config manager_config_{};
  // The bridge samples this at construction, so a test must set it before resetManager().
  uint32_t bridge_buffer_limit_{1024 * 1024};
  InMemoryExternalBufferFactory factory_;
  PostingExternalBufferFactory posting_factory_;
  WriteFailingExternalBufferFactory write_failing_factory_;
  // Bridges outlive the managers that reference them.
  std::vector<std::unique_ptr<FakeBridge>> bridges_;
  FakeBridge* bridge_{nullptr};
  std::shared_ptr<Coroutine::DispatcherExecutor> executor_{
      std::make_shared<Coroutine::DispatcherExecutor>(dispatcher_)};
  IngestionBufferManagerPtr manager_;
  PayloadReaderSharedPtr exported_reader_;
};

// Offloaded chunks export a pending PayloadReader that becomes readable once the flush completes.
TEST_F(IngestionBufferManagerTest, OffloadsAndExportsReadablePayload) {
  Buffer::OwnedImpl chunk1("{\"messages\":");
  manager_->onData(chunk1);
  Buffer::OwnedImpl chunk2("[\"hi\"]}");
  manager_->onData(chunk2);
  manager_->endStream();

  PayloadReaderSharedPtr reader = IngestionBufferManager::exportPayloadReader(std::move(manager_));
  ASSERT_EQ(manager_, nullptr);
  EXPECT_FALSE(reader->allBytesReadable());
  EXPECT_EQ(reader->length(), 19);

  EXPECT_EQ(readAll(*reader), "{\"messages\":[\"hi\"]}");
  EXPECT_TRUE(reader->allBytesReadable());
}

// With no body offloaded the manager reports empty(), so callers know there is nothing to flush.
TEST_F(IngestionBufferManagerTest, EmptyWhenNoDataOffloaded) {
  EXPECT_TRUE(manager_->empty());
  Buffer::OwnedImpl body("x");
  manager_->onData(body);
  EXPECT_FALSE(manager_->empty());
}

// Even with max_in_memory_bytes == 0, an empty body creates no ExternalBuffer and exports an
// immediately readable zero-length PayloadReader.
TEST_F(IngestionBufferManagerTest, EmptyBodyExportsInMemoryReaderWithoutCreatingStore) {
  resetManager(posting_factory_);
  Buffer::OwnedImpl empty;
  manager_->onData(empty);
  manager_->endStream();

  PayloadReaderSharedPtr reader = IngestionBufferManager::exportPayloadReader(std::move(manager_));
  EXPECT_EQ(posting_factory_.create_calls_, 0);
  EXPECT_TRUE(reader->allBytesReadable());
  EXPECT_EQ(reader->length(), 0);
  EXPECT_EQ(readAll(*reader), "");
}

// length() reports the total accepted so far, including not-yet-durable bytes.
TEST_F(IngestionBufferManagerTest, LengthCountsNotYetDurableBytes) {
  Buffer::OwnedImpl chunk1("abc");
  manager_->onData(chunk1);
  Buffer::OwnedImpl chunk2("defg");
  manager_->onData(chunk2);
  manager_->endStream();
  EXPECT_EQ(manager_->length(), 7);
  drain();
  EXPECT_EQ(manager_->length(), 7);
}

// Not-yet-durable bytes crossing the buffer limit pause the data source via the bridge; once the
// write completes and they drain, the source resumes.
TEST_F(IngestionBufferManagerTest, IngestBackpressureDrivesSourceFlowControl) {
  bridge_buffer_limit_ = 100;
  resetManager(factory_);

  Buffer::OwnedImpl body(std::string(150, 'x'));
  manager_->onData(body);
  EXPECT_EQ(bridge_->pause_source_calls_, 1);
  EXPECT_EQ(bridge_->resume_source_calls_, 0);

  drain();
  EXPECT_EQ(bridge_->resume_source_calls_, 1);
}

// Sub-threshold frames are batched and coalesce into a single write flushed at endStream().
TEST_F(IngestionBufferManagerTest, BatchesSmallFramesUntilEndStream) {
  resetManager(posting_factory_);

  Buffer::OwnedImpl f1("aaa");
  Buffer::OwnedImpl f2("bbb");
  manager_->onData(f1);
  manager_->onData(f2);

  PostingExternalBuffer* buffer = posting_factory_.last_;
  ASSERT_NE(buffer, nullptr);
  EXPECT_EQ(buffer->write_calls_, 0);

  Buffer::OwnedImpl f3("cc");
  manager_->onData(f3);
  manager_->endStream();

  EXPECT_EQ(buffer->write_calls_, 1);
  EXPECT_THAT(buffer->write_sizes_, testing::ElementsAre(8));
  EXPECT_THAT(buffer->write_end_streams_, testing::ElementsAre(true));
  EXPECT_EQ(exportAndReadAll(), "aaabbbcc");
}

// A frame at the flush threshold is written immediately; frames arriving while that write is in
// flight coalesce into one follow-up write without overlapping writes.
TEST_F(IngestionBufferManagerTest, SerializesAndCoalescesQueuedWrites) {
  resetManager(posting_factory_);

  const uint64_t threshold = 64 * 1024;
  const std::string chunk(threshold, 'x');
  Buffer::OwnedImpl f1(chunk);
  Buffer::OwnedImpl f2(chunk);
  Buffer::OwnedImpl f3(chunk);
  manager_->onData(f1);
  manager_->onData(f2);
  manager_->onData(f3);
  manager_->endStream();

  PostingExternalBuffer* buffer = posting_factory_.last_;
  ASSERT_NE(buffer, nullptr);
  EXPECT_EQ(buffer->write_calls_, 1);

  EXPECT_EQ(exportAndReadAll(), chunk + chunk + chunk);
  EXPECT_EQ(buffer->write_calls_, 2);
  EXPECT_THAT(buffer->write_sizes_, testing::ElementsAre(threshold, 2 * threshold));
  EXPECT_THAT(buffer->write_end_streams_, testing::ElementsAre(false, true));
}

// When the last data write already drained the backlog before endStream(), the manager still
// issues one zero-length terminal write carrying end_stream.
TEST_F(IngestionBufferManagerTest, EndStreamAfterDrainedBacklogIssuesTerminalWrite) {
  resetManager(posting_factory_);

  const std::string chunk(64 * 1024, 'x');
  Buffer::OwnedImpl frame(chunk);
  manager_->onData(frame);
  PostingExternalBuffer* buffer = posting_factory_.last_;
  ASSERT_NE(buffer, nullptr);
  EXPECT_EQ(buffer->write_calls_, 1);
  drain();

  manager_->endStream();
  EXPECT_EQ(buffer->write_calls_, 2);
  EXPECT_THAT(buffer->write_sizes_, testing::ElementsAre(chunk.size(), 0));
  EXPECT_THAT(buffer->write_end_streams_, testing::ElementsAre(false, true));

  EXPECT_EQ(exportAndReadAll(), chunk);
  EXPECT_EQ(buffer->write_calls_, 2);
}

// endStream() while a data write is in flight is carried by one zero-length follow-up write.
TEST_F(IngestionBufferManagerTest, EndStreamDuringInFlightWriteIssuesOneTerminalWrite) {
  resetManager(posting_factory_);

  const std::string chunk(64 * 1024, 'x');
  Buffer::OwnedImpl frame(chunk);
  manager_->onData(frame);
  manager_->endStream();
  PostingExternalBuffer* buffer = posting_factory_.last_;
  ASSERT_NE(buffer, nullptr);
  EXPECT_EQ(buffer->write_calls_, 1);

  EXPECT_EQ(exportAndReadAll(), chunk);
  EXPECT_EQ(buffer->write_calls_, 2);
  EXPECT_THAT(buffer->write_sizes_, testing::ElementsAre(chunk.size(), 0));
  EXPECT_THAT(buffer->write_end_streams_, testing::ElementsAre(false, true));
}

// A last frame passed with end_stream is written once, carrying end_stream.
TEST_F(IngestionBufferManagerTest, FinalFrameWithEndStreamIsWrittenOnce) {
  resetManager(posting_factory_);

  const std::string chunk(64 * 1024, 'x');
  Buffer::OwnedImpl frame(chunk);
  manager_->onData(frame, /*end_stream=*/true);
  PostingExternalBuffer* buffer = posting_factory_.last_;
  ASSERT_NE(buffer, nullptr);
  manager_->endStream();
  EXPECT_EQ(buffer->write_calls_, 1);

  EXPECT_EQ(exportAndReadAll(), chunk);
  EXPECT_EQ(buffer->write_calls_, 1);
  EXPECT_THAT(buffer->write_sizes_, testing::ElementsAre(chunk.size()));
  EXPECT_THAT(buffer->write_end_streams_, testing::ElementsAre(true));
}

// A last frame passed with end_stream during an in-flight write folds into the follow-up write.
TEST_F(IngestionBufferManagerTest, FinalFrameWithEndStreamDuringInFlightWriteFoldsIntoFollowUp) {
  resetManager(posting_factory_);

  const std::string chunk(64 * 1024, 'x');
  const std::string tail(16, 'y');
  Buffer::OwnedImpl frame(chunk);
  Buffer::OwnedImpl last_frame(tail);
  manager_->onData(frame);
  manager_->onData(last_frame, /*end_stream=*/true);
  PostingExternalBuffer* buffer = posting_factory_.last_;
  ASSERT_NE(buffer, nullptr);
  EXPECT_EQ(buffer->write_calls_, 1);

  EXPECT_EQ(exportAndReadAll(), chunk + tail);
  EXPECT_EQ(buffer->write_calls_, 2);
  EXPECT_THAT(buffer->write_sizes_, testing::ElementsAre(chunk.size(), tail.size()));
  EXPECT_THAT(buffer->write_end_streams_, testing::ElementsAre(false, true));
}

// An empty end_stream frame after the backlog has drained issues a zero-length terminal write.
TEST_F(IngestionBufferManagerTest, EmptyFinalFrameAfterDrainedBacklogIssuesTerminalWrite) {
  resetManager(posting_factory_);

  const std::string chunk(64 * 1024, 'x');
  Buffer::OwnedImpl frame(chunk);
  manager_->onData(frame);
  PostingExternalBuffer* buffer = posting_factory_.last_;
  ASSERT_NE(buffer, nullptr);
  drain();

  Buffer::OwnedImpl empty;
  manager_->onData(empty, /*end_stream=*/true);
  EXPECT_EQ(buffer->write_calls_, 2);
  EXPECT_THAT(buffer->write_sizes_, testing::ElementsAre(chunk.size(), 0));
  EXPECT_THAT(buffer->write_end_streams_, testing::ElementsAre(false, true));
  EXPECT_EQ(exportAndReadAll(), chunk);
}

// A small body passed with end_stream stays in memory and creates no ExternalBuffer.
TEST_F(IngestionBufferManagerTest, FinalFrameWithEndStreamWithinInMemoryTierCreatesNoStore) {
  manager_config_.max_in_memory_bytes = 1024;
  resetManager(posting_factory_);

  Buffer::OwnedImpl body("{}");
  manager_->onData(body, /*end_stream=*/true);
  manager_->endStream();
  EXPECT_EQ(posting_factory_.create_calls_, 0);
  ASSERT_NE(manager_->inMemoryBytes(), nullptr);
  EXPECT_EQ(manager_->inMemoryBytes()->toString(), "{}");

  PayloadReaderSharedPtr reader = IngestionBufferManager::exportPayloadReader(std::move(manager_));
  EXPECT_TRUE(reader->allBytesReadable());
  EXPECT_EQ(readAll(*reader), "{}");
}

// Data after end of stream is reported via ENVOY_BUG and dropped.
TEST_F(IngestionBufferManagerTest, DataAfterEndStreamIsReportedAndDropped) {
  resetManager(posting_factory_);

  const std::string chunk(64 * 1024, 'x');
  Buffer::OwnedImpl frame(chunk);
  manager_->onData(frame, /*end_stream=*/true);
  PostingExternalBuffer* buffer = posting_factory_.last_;
  ASSERT_NE(buffer, nullptr);

  Buffer::OwnedImpl late("late");
  EXPECT_ENVOY_BUG(manager_->onData(late), "data after end of stream");
  drain();
  EXPECT_THAT(buffer->write_end_streams_, testing::ElementsAre(true));
}

// A write failure surfaces an unrecoverable error through the bridge and fails the exported reader.
TEST_F(IngestionBufferManagerTest, WriteErrorFailsStream) {
  resetManager(write_failing_factory_);

  Buffer::OwnedImpl body("payload");
  manager_->onData(body);
  manager_->endStream();
  PayloadReaderSharedPtr reader = IngestionBufferManager::exportPayloadReader(std::move(manager_));

  EXPECT_EQ(bridge_->error_calls_, 0);
  drain();

  EXPECT_EQ(bridge_->error_calls_, 1);
  EXPECT_TRUE(reader->hasFailed());
  EXPECT_FALSE(reader->allBytesReadable());
}

// Once the exported reader expires before a posted write failure arrives, the self-owned manager
// tears down silently without touching the bridge error hook.
TEST_F(IngestionBufferManagerTest, ErrorAfterReaderDropIsInert) {
  resetManager(write_failing_factory_);

  Buffer::OwnedImpl body("payload");
  manager_->onData(body);
  manager_->endStream();
  PayloadReaderSharedPtr reader = IngestionBufferManager::exportPayloadReader(std::move(manager_));
  reader.reset();

  drain();
  EXPECT_EQ(bridge_->error_calls_, 0);
}

// Destroying the manager before exportPayloadReader() cancels any posted write failure so the
// bridge error hook is not invoked.
TEST_F(IngestionBufferManagerTest, WriteErrorAfterDestroyBeforeExportIsInert) {
  resetManager(write_failing_factory_);

  Buffer::OwnedImpl body("payload");
  manager_->onData(body);
  manager_->endStream();
  manager_.reset();

  drain();
  EXPECT_EQ(bridge_->error_calls_, 0);
}

// A payload staying within the in-memory limit never creates a store or pauses the source.
TEST_F(IngestionBufferManagerTest, PayloadUnderTheInMemoryLimitSkipsStorage) {
  manager_config_.max_in_memory_bytes = 1024;
  resetManager(posting_factory_);

  Buffer::OwnedImpl chunk1("{\"messages\":");
  manager_->onData(chunk1);
  Buffer::OwnedImpl chunk2("[\"hello\"]}");
  manager_->onData(chunk2);
  manager_->endStream();
  EXPECT_EQ(posting_factory_.create_calls_, 0);
  EXPECT_EQ(manager_->length(), 22);
  EXPECT_FALSE(manager_->empty());
  ASSERT_NE(manager_->inMemoryBytes(), nullptr);

  PayloadReaderSharedPtr reader = IngestionBufferManager::exportPayloadReader(std::move(manager_));
  EXPECT_TRUE(reader->allBytesReadable());
  EXPECT_EQ(readAll(*reader), "{\"messages\":[\"hello\"]}");
  EXPECT_EQ(posting_factory_.create_calls_, 0);
  EXPECT_EQ(bridge_->pause_source_calls_, 0);
}

// Crossing the in-memory limit creates the store and offloads everything held up to that point.
TEST_F(IngestionBufferManagerTest, CrossingTheInMemoryLimitOffloadsEverything) {
  manager_config_.max_in_memory_bytes = 8;
  resetManager(posting_factory_);

  Buffer::OwnedImpl chunk1("12345678");
  manager_->onData(chunk1);
  EXPECT_EQ(posting_factory_.create_calls_, 0);
  EXPECT_NE(manager_->inMemoryBytes(), nullptr);

  Buffer::OwnedImpl chunk2("9");
  manager_->onData(chunk2);
  ASSERT_EQ(posting_factory_.create_calls_, 1);
  EXPECT_EQ(manager_->inMemoryBytes(), nullptr);

  manager_->endStream();
  drain();
  ASSERT_NE(posting_factory_.last_, nullptr);
  ASSERT_EQ(posting_factory_.last_->write_calls_, 1);
  EXPECT_EQ(posting_factory_.last_->write_sizes_[0], 9);

  PayloadReaderSharedPtr reader = IngestionBufferManager::exportPayloadReader(std::move(manager_));
  EXPECT_TRUE(reader->allBytesReadable());
  EXPECT_EQ(readAll(*reader), "123456789");
}

// Destroying a spilled IngestionBufferManager while writes are in-flight or pending releases its
// unacked byte count back to the bridge so ingest back-pressure does not deadlock the stream.
TEST_F(IngestionBufferManagerTest, DestroyReleasesUnackedBytesAndUnpausesSource) {
  bridge_buffer_limit_ = 1024;
  resetManager(posting_factory_);

  Buffer::OwnedImpl body(std::string(2048, 'a'));
  manager_->onData(body);
  EXPECT_TRUE(bridge_->ingestPaused());
  EXPECT_EQ(bridge_->pause_source_calls_, 1);
  EXPECT_EQ(bridge_->resume_source_calls_, 0);

  manager_.reset();
  EXPECT_FALSE(bridge_->ingestPaused());
  EXPECT_EQ(bridge_->resume_source_calls_, 1);
}

// Destroying FilterChainBridge while an IngestionBufferManager is still alive detaches all
// registered managers so subsequent destruction does not touch the destroyed bridge.
TEST_F(IngestionBufferManagerTest, BridgeDestructionDetachesRegisteredManagers) {
  auto local_bridge = std::make_unique<FakeBridge>(dispatcher_, 1024);
  auto local_manager = std::make_unique<IngestionBufferManager>(IngestionBufferManager::Config{},
                                                                factory_, *local_bridge);

  Buffer::OwnedImpl body("payload");
  local_manager->onData(body);
  local_manager->endStream();

  local_bridge.reset();
  local_manager.reset();
}

// Write failure completion that triggers onUnrecoverableError() and drops the last external
// IngestionBufferManagerPtr while onWriteComplete() is on the call stack must not cause UAF.
TEST_F(IngestionBufferManagerTest, SynchronousDeallocationDuringWriteFailureDoesNotUAF) {
  manager_config_.max_in_memory_bytes = 0;
  IngestionBufferManagerPtr local_manager = makeManager(write_failing_factory_);

  bridge_->on_error_ = [&]() {
    bridge_->detachFromFilterChain();
    local_manager.reset();
  };

  Buffer::OwnedImpl body(std::string(128 * 1024, 'x'));
  local_manager->onData(body);
  drain();

  EXPECT_EQ(local_manager, nullptr);
  EXPECT_EQ(bridge_->error_calls_, 1);
}

// If onDestroy() releases unacked bytes, which lowers ingest back-pressure and calls
// resumeSource(), and resumeSource() synchronously triggers bridge_.detachFromFilterChain(),
// unregistering before releaseUnacked() prevents an infinite loop.
TEST_F(IngestionBufferManagerTest,
       SynchronousDetachDuringResumeSourceInOnDestroyDoesNotInfiniteLoop) {
  bridge_buffer_limit_ = 1024;
  resetManager(posting_factory_);

  Buffer::OwnedImpl body(std::string(2048, 'a'));
  manager_->onData(body);
  ASSERT_TRUE(bridge_->ingestPaused());

  bridge_->on_resume_source_ = [this]() { bridge_->detachFromFilterChain(); };

  manager_.reset();
  EXPECT_EQ(bridge_->resume_source_calls_, 1);
}

// When an IngestionBufferManager holds a sub-WriteFlushThreshold pending backlog (> low_watermark_)
// while ingestPaused() is false, and a second charger (such as ScopedUnacked) pushes unacked_ over
// high_watermark_, the bridge notifies registered IngestionBufferManagers to flush so unacked_
// drains.
TEST_F(IngestionBufferManagerTest, SubThresholdPendingFlushedWhenExternalChargerPausesIngest) {
  bridge_buffer_limit_ = 40 * 1024;
  resetManager(posting_factory_);

  Buffer::OwnedImpl chunk(std::string(30 * 1024, 'a'));
  manager_->onData(chunk);
  EXPECT_FALSE(bridge_->ingestPaused());
  EXPECT_EQ(posting_factory_.last_->write_calls_, 0);

  {
    FilterChainBridge::ScopedUnacked unacked(*bridge_, 20 * 1024);
    EXPECT_TRUE(bridge_->ingestPaused());
    EXPECT_EQ(posting_factory_.last_->write_calls_, 1);
    drain();
  }

  EXPECT_FALSE(bridge_->ingestPaused());
  EXPECT_EQ(bridge_->resume_source_calls_, 1);
}

// When exportPayloadReader() leaves a still-flushing IngestionBufferManager self-owned, dropping
// the PayloadReader causes the next write completion to skip any remaining backlog, release unacked
// bytes, and destroy the manager without surfacing errors.
TEST_F(IngestionBufferManagerTest,
       DroppingPendingPayloadReaderCleansUpSelfOwnedManagerOnWriteCompletion) {
  bridge_buffer_limit_ = 32 * 1024;
  resetManager(posting_factory_);

  Buffer::OwnedImpl chunk1(std::string(64 * 1024, 'a'));
  manager_->onData(chunk1, /*end_stream=*/false);
  Buffer::OwnedImpl chunk2(std::string(16 * 1024, 'b'));
  manager_->onData(chunk2, /*end_stream=*/true);
  ASSERT_TRUE(bridge_->ingestPaused());
  ASSERT_EQ(posting_factory_.last_->write_calls_, 1);

  PayloadReaderSharedPtr reader = IngestionBufferManager::exportPayloadReader(std::move(manager_));
  ASSERT_EQ(manager_, nullptr);
  EXPECT_FALSE(reader->allBytesReadable());

  // Drop the sole reader while write #1 is still in flight; completing write #1 must abort
  // flushing chunk2, release unacked bytes, and destroy the self-owned manager.
  reader.reset();
  drain();

  EXPECT_FALSE(bridge_->ingestPaused());
  EXPECT_EQ(bridge_->error_calls_, 0);
  EXPECT_EQ(bridge_->resume_source_calls_, 1);
}

// When exportPayloadReader() leaves a still-flushing IngestionBufferManager self-owned, detaching
// the FilterChainBridge must immediately fail the PayloadReader and destroy the self-owned manager
// even if the caller retains the PayloadReaderSharedPtr past bridge destruction.
TEST_F(IngestionBufferManagerTest, DetachingBridgeDestroysSelfOwnedManagerEvenWhileReaderSurvives) {
  auto local_bridge = std::make_unique<FakeBridge>(dispatcher_, 1024 * 1024);
  auto local_manager = std::make_unique<IngestionBufferManager>(IngestionBufferManager::Config{},
                                                                posting_factory_, *local_bridge);

  Buffer::OwnedImpl body(std::string(64 * 1024, 'x'));
  local_manager->onData(body, /*end_stream=*/true);
  PayloadReaderSharedPtr reader =
      IngestionBufferManager::exportPayloadReader(std::move(local_manager));
  ASSERT_EQ(local_manager, nullptr);
  EXPECT_FALSE(reader->allBytesReadable());

  local_bridge->detachFromFilterChain();
  EXPECT_TRUE(reader->hasFailed());
  EXPECT_FALSE(reader->allBytesReadable());

  // Destroying the bridge before draining or dropping `reader` must not UAF.
  local_bridge.reset();
  drain();
  EXPECT_TRUE(reader->hasFailed());
}

// When a self-owned flushing IngestionBufferManager's write fails and triggers synchronous bridge
// detachment and reader drop inside onUnrecoverableError(), onWriteComplete() must not UAF.
TEST_F(IngestionBufferManagerTest, SelfOwnedWriteFailureWithSynchronousDetachDoesNotUAF) {
  manager_config_.max_in_memory_bytes = 0;
  IngestionBufferManagerPtr local_manager = makeManager(write_failing_factory_);

  Buffer::OwnedImpl body(std::string(128 * 1024, 'x'));
  local_manager->onData(body, /*end_stream=*/true);
  PayloadReaderSharedPtr reader =
      IngestionBufferManager::exportPayloadReader(std::move(local_manager));
  ASSERT_EQ(local_manager, nullptr);

  bridge_->on_error_ = [&]() {
    bridge_->detachFromFilterChain();
    reader.reset();
  };

  drain();
  EXPECT_EQ(reader, nullptr);
  EXPECT_EQ(bridge_->error_calls_, 1);
}

// A synchronous ExternalBuffer::write() failure triggered reentrantly from bridge_.addUnacked() ->
// onIngestPaused() that destroys the IngestionBufferManager must not UAF when addUnacked() unwinds.
TEST_F(IngestionBufferManagerTest, SynchronousWriteFailureDuringAddUnackedDoesNotUAF) {
  class SyncFailingWriteBuffer : public ExternalBuffer {
  public:
    void write(Buffer::InstancePtr, bool, WriteCallback cb) override {
      cb(ExternalBufferStatus::Error);
    }
    void read(uint64_t, uint64_t, ReadCallback cb) override {
      cb(ExternalBufferStatus::Error, nullptr);
    }
    uint64_t length() const override { return 0; }
  };
  class SyncFailingWriteFactory : public ExternalBufferFactory {
  public:
    using ExternalBufferFactory::createBuffer;
    ExternalBufferPtr createBuffer(Event::Dispatcher&) override {
      return std::make_unique<SyncFailingWriteBuffer>();
    }
  };

  bridge_buffer_limit_ = 1024;
  manager_config_.max_in_memory_bytes = 0;
  SyncFailingWriteFactory sync_failing_factory;
  IngestionBufferManagerPtr local_manager = makeManager(sync_failing_factory);

  bridge_->on_error_ = [&]() {
    bridge_->detachFromFilterChain();
    local_manager.reset();
  };

  Buffer::OwnedImpl body(std::string(2048, 'x'));
  local_manager->onData(body);

  EXPECT_EQ(local_manager, nullptr);
  EXPECT_EQ(bridge_->error_calls_, 1);
}

// Calling onData() or endStream() after onDestroy() must drain the input and never resurrect an
// ExternalBuffer on a destroyed IngestionBufferManager.
TEST_F(IngestionBufferManagerTest, OnDataAndEndStreamAfterDestroyAreNoOps) {
  class CountingFactory : public ExternalBufferFactory {
  public:
    using ExternalBufferFactory::createBuffer;
    ExternalBufferPtr createBuffer(Event::Dispatcher& dispatcher) override {
      ++create_calls;
      return inner.createBuffer(dispatcher);
    }
    InMemoryExternalBufferFactory inner;
    int create_calls{0};
  };

  CountingFactory counting_factory;
  manager_config_.max_in_memory_bytes = 0;
  resetManager(counting_factory);
  bridge_->detachFromFilterChain();

  Buffer::OwnedImpl body("late bytes");
  manager_->onData(body);
  manager_->endStream();

  EXPECT_EQ(body.length(), 0);
  EXPECT_EQ(counting_factory.create_calls, 0);
  EXPECT_FALSE(bridge_->ingestPaused());
}

// Calling endStream() or onData(..., /*end_stream=*/true) followed by exportPayloadReader() after
// a write failure or onDestroy() must return a failed PayloadReader without hitting
// ASSERT(end_stream_seen_).
TEST_F(IngestionBufferManagerTest, ExportAfterWriteFailureAndAfterDestroyReturnsFailedReader) {
  manager_config_.max_in_memory_bytes = 0;

  // 1) After an async write failure + endStream().
  {
    IngestionBufferManagerPtr local_manager = makeManager(write_failing_factory_);
    Buffer::OwnedImpl body(std::string(64 * 1024, 'x'));
    local_manager->onData(body);
    drain();
    local_manager->endStream();
    PayloadReaderSharedPtr reader =
        IngestionBufferManager::exportPayloadReader(std::move(local_manager));
    ASSERT_NE(reader, nullptr);
    EXPECT_TRUE(reader->hasFailed());
    EXPECT_EQ(reader->length(), 64 * 1024);
  }

  // 2) After an async write failure + onData(..., /*end_stream=*/true).
  {
    IngestionBufferManagerPtr local_manager = makeManager(write_failing_factory_);
    Buffer::OwnedImpl chunk1(std::string(64 * 1024, 'x'));
    local_manager->onData(chunk1);
    drain();
    Buffer::OwnedImpl chunk2("tail");
    local_manager->onData(chunk2, /*end_stream=*/true);
    EXPECT_EQ(chunk2.length(), 0);
    PayloadReaderSharedPtr reader =
        IngestionBufferManager::exportPayloadReader(std::move(local_manager));
    ASSERT_NE(reader, nullptr);
    EXPECT_TRUE(reader->hasFailed());
  }

  // 3) After bridge detach + endStream().
  {
    IngestionBufferManagerPtr local_manager = makeManager(factory_);
    bridge_->detachFromFilterChain();
    local_manager->endStream();
    PayloadReaderSharedPtr reader =
        IngestionBufferManager::exportPayloadReader(std::move(local_manager));
    ASSERT_NE(reader, nullptr);
    EXPECT_TRUE(reader->hasFailed());
  }
}

// A synchronous ExternalBuffer::write(Ok) on a follow-up write of a self-owned
// IngestionBufferManager must complete the PayloadReader handoff and tear down self_owner_ cleanly
// without UAF.
TEST_F(IngestionBufferManagerTest, SynchronousWriteOkCompletesSelfOwnedFollowUpWrite) {
  class HybridSyncOkBuffer : public ExternalBuffer {
  public:
    void write(Buffer::InstancePtr data, bool, WriteCallback cb) override {
      stored_ += data->toString();
      if (write_count_++ == 0) {
        pending_cb_ = std::move(cb);
        return;
      }
      cb(ExternalBufferStatus::Ok);
    }
    void read(uint64_t offset, uint64_t length, ReadCallback cb) override {
      auto out = std::make_unique<Buffer::OwnedImpl>();
      out->add(stored_.data() + offset, length);
      cb(ExternalBufferStatus::Ok, std::move(out));
    }
    uint64_t length() const override { return stored_.size(); }

    void completeFirstWrite() {
      WriteCallback cb = std::move(pending_cb_);
      pending_cb_ = nullptr;
      ASSERT_NE(cb, nullptr);
      cb(ExternalBufferStatus::Ok);
    }

  private:
    std::string stored_;
    int write_count_{0};
    WriteCallback pending_cb_;
  };
  class HybridSyncOkFactory : public ExternalBufferFactory {
  public:
    using ExternalBufferFactory::createBuffer;
    ExternalBufferPtr createBuffer(Event::Dispatcher&) override {
      auto buf = std::make_unique<HybridSyncOkBuffer>();
      last_buffer = buf.get();
      return buf;
    }
    HybridSyncOkBuffer* last_buffer{nullptr};
  };

  HybridSyncOkFactory hybrid_factory;
  manager_config_.max_in_memory_bytes = 0;
  IngestionBufferManagerPtr local_manager = makeManager(hybrid_factory);

  const std::string part1(64 * 1024, 'a');
  const std::string part2 = "tail-bytes";
  Buffer::OwnedImpl b1(part1);
  local_manager->onData(b1, /*end_stream=*/false);
  ASSERT_NE(hybrid_factory.last_buffer, nullptr);

  Buffer::OwnedImpl b2(part2);
  local_manager->onData(b2, /*end_stream=*/true);

  PayloadReaderSharedPtr reader =
      IngestionBufferManager::exportPayloadReader(std::move(local_manager));
  ASSERT_EQ(local_manager, nullptr);
  EXPECT_FALSE(reader->allBytesReadable());

  // Completing write #1 triggers write #2 synchronously inside maybeIssueWrite(), which completes
  // handoff and destroys self_owner_ before the outer onWriteComplete() returns.
  hybrid_factory.last_buffer->completeFirstWrite();
  EXPECT_TRUE(reader->allBytesReadable());
  EXPECT_FALSE(reader->hasFailed());
  EXPECT_EQ(reader->length(), part1.size() + part2.size());
  EXPECT_EQ(readAll(*reader), part1 + part2);
}

// If an already-durable ExternalBuffer reports a different length than the bytes accepted,
// exportPayloadReader() returns a failed reader (matching completeExternalHandoff()).
TEST_F(IngestionBufferManagerTest,
       ExportDurableExternalBufferWithLengthMismatchReturnsFailedReader) {
  class ShortLengthBuffer : public ExternalBuffer {
  public:
    void write(Buffer::InstancePtr, bool, WriteCallback cb) override {
      cb(ExternalBufferStatus::Ok);
    }
    void read(uint64_t, uint64_t, ReadCallback cb) override {
      cb(ExternalBufferStatus::Error, nullptr);
    }
    uint64_t length() const override { return 1; }
  };
  class ShortLengthFactory : public ExternalBufferFactory {
  public:
    using ExternalBufferFactory::createBuffer;
    ExternalBufferPtr createBuffer(Event::Dispatcher&) override {
      return std::make_unique<ShortLengthBuffer>();
    }
  };

  ShortLengthFactory short_factory;
  manager_config_.max_in_memory_bytes = 0;
  IngestionBufferManagerPtr local_manager = makeManager(short_factory);
  Buffer::OwnedImpl body("hello world");
  local_manager->onData(body, /*end_stream=*/true);

  PayloadReaderSharedPtr reader =
      IngestionBufferManager::exportPayloadReader(std::move(local_manager));
  ASSERT_NE(reader, nullptr);
  EXPECT_TRUE(reader->hasFailed());
  EXPECT_EQ(reader->length(), 11);
}

// When an async write fails while ingest back-pressure is active, onWriteComplete(Error) notifies
// the bridge (detaching it) before releasing unacked bytes so resumeSource() is not triggered on
// the dying stream.
TEST_F(IngestionBufferManagerTest, WriteFailureWhileIngestPausedDoesNotResumeSource) {
  bridge_buffer_limit_ = 1024;
  manager_config_.max_in_memory_bytes = 0;
  IngestionBufferManagerPtr local_manager = makeManager(write_failing_factory_);

  Buffer::OwnedImpl body(std::string(2048, 'x'));
  local_manager->onData(body);
  ASSERT_TRUE(bridge_->ingestPaused());
  ASSERT_EQ(bridge_->pause_source_calls_, 1);

  drain();
  EXPECT_EQ(bridge_->error_calls_, 1);
  EXPECT_TRUE(bridge_->detached());
  EXPECT_EQ(bridge_->resume_source_calls_, 0);
}

} // namespace
} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
