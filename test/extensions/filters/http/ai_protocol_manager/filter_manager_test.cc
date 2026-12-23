#include <memory>
#include <string>
#include <vector>

#include "source/common/buffer/buffer_impl.h"
#include "source/common/coroutine/async_queue.h"
#include "source/common/coroutine/dispatcher_executor.h"
#include "source/common/coroutine/launch.h"
#include "source/common/coroutine/status_macros.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_request.h"
#include "source/extensions/filters/http/ai_protocol_manager/chain_writer.h"
#include "source/extensions/filters/http/ai_protocol_manager/external_buffer_impl.h"
#include "source/extensions/filters/http/ai_protocol_manager/filter_manager.h"
#include "source/extensions/filters/http/ai_protocol_manager/ingestion_buffer_manager.h"
#include "source/extensions/filters/http/ai_protocol_manager/json_with_ext_buf.h"
#include "source/extensions/filters/http/ai_protocol_manager/payload_reader.h"
#include "source/extensions/filters/http/ai_protocol_manager/serializer.h"

#include "test/extensions/filters/http/ai_protocol_manager/fake_bridge.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"
#include "nlohmann/json.hpp"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {
namespace {

using ::Envoy::StatusHelpers::HasStatusCode;

class FilterManagerTest : public testing::Test {
public:
  FilterManagerTest()
      : api_(Api::createApiForTest()), dispatcher_(api_->allocateDispatcher("test")), factory_(),
        bridge_(*dispatcher_), writer_(bridge_),
        stream_info_(api_->timeSource(), nullptr, StreamInfo::FilterState::LifeSpan::FilterChain) {}

  void drain() {
    for (int i = 0; i < 20; ++i) {
      dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
    }
  }

  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  InMemoryExternalBufferFactory factory_;
  // Declared before writer_ so it outlives it.
  FakeBridge bridge_;
  ChainWriter writer_;
  StreamInfo::StreamInfoImpl stream_info_;
};

// 0-filter pass-through
TEST_F(FilterManagerTest, ZeroFilterPassThrough) {
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-4"}});

  std::vector<AiFilterSharedPtr> filters;
  FilterManager manager(std::move(filters));

  absl::Status status;
  bool completed = false;

  manager.startRequest(std::move(doc), &writer_, *dispatcher_, stream_info_,
                       [&status, &completed](absl::Status s) {
                         status = std::move(s);
                         completed = true;
                       });

  drain();
  EXPECT_TRUE(completed);
  ASSERT_OK(status);

  auto parsed = nlohmann::json::parse(bridge_.injected_.toString());
  EXPECT_EQ(parsed["model"], "gpt-4");

  auto* fs = stream_info_.filterState()->getDataReadOnly<APMRequestPayloadIndex>(
      APMRequestPayloadIndex::kFilterStateKey);
  ASSERT_NE(fs, nullptr);
  EXPECT_EQ(fs->index().json()["model"], "gpt-4");
}

class TestMutationFilter : public AiFilter {
public:
  explicit TestMutationFilter(std::string target_model) : target_model_(std::move(target_model)) {}

  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                       AiRequestPropagator propagate_request,
                                       LocalReplier) override {
    ASSIGN_OR_CO_RETURN(AiRequestPtr req, co_await std::move(receive_request)());
    req->json()["model"] = target_model_;
    co_return co_await std::move(propagate_request)(std::move(req));
  }

private:
  std::string target_model_;
};

TEST_F(FilterManagerTest, SingleFilterMutation) {
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-3.5"}});

  std::vector<AiFilterSharedPtr> filters;
  filters.push_back(std::make_unique<TestMutationFilter>("gpt-4-turbo"));

  FilterManager manager(std::move(filters));

  absl::Status status;
  bool completed = false;
  manager.startRequest(std::move(doc), &writer_, *dispatcher_, stream_info_,
                       [&status, &completed](absl::Status s) {
                         status = std::move(s);
                         completed = true;
                       });

  drain();
  EXPECT_TRUE(completed);
  ASSERT_OK(status);

  auto parsed = nlohmann::json::parse(bridge_.injected_.toString());
  EXPECT_EQ(parsed["model"], "gpt-4-turbo");
}

class TestFieldAdderFilter : public AiFilter {
public:
  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                       AiRequestPropagator propagate_request,
                                       LocalReplier) override {
    ASSIGN_OR_CO_RETURN(AiRequestPtr req, co_await std::move(receive_request)());
    req->json()["temperature"] = 0.5;
    co_return co_await std::move(propagate_request)(std::move(req));
  }
};

class TestFieldModifierFilter : public AiFilter {
public:
  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                       AiRequestPropagator propagate_request,
                                       LocalReplier) override {
    ASSIGN_OR_CO_RETURN(AiRequestPtr req, co_await std::move(receive_request)());
    EXPECT_DOUBLE_EQ(req->json()["temperature"].get<double>(), 0.5);
    req->json()["temperature"] = 0.9;
    co_return co_await std::move(propagate_request)(std::move(req));
  }
};

TEST_F(FilterManagerTest, MultiFilterPipeline) {
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-4"}});

  std::vector<AiFilterSharedPtr> filters;
  filters.push_back(std::make_unique<TestFieldAdderFilter>());
  filters.push_back(std::make_unique<TestFieldModifierFilter>());

  FilterManager manager(std::move(filters));

  absl::Status status;
  bool completed = false;
  manager.startRequest(std::move(doc), &writer_, *dispatcher_, stream_info_,
                       [&status, &completed](absl::Status s) {
                         status = std::move(s);
                         completed = true;
                       });

  drain();
  EXPECT_TRUE(completed);
  ASSERT_OK(status);

  auto parsed = nlohmann::json::parse(bridge_.injected_.toString());
  EXPECT_EQ(parsed["model"], "gpt-4");
  EXPECT_DOUBLE_EQ(parsed["temperature"].get<double>(), 0.9);
}

class TestErrorFilter : public AiFilter {
public:
  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request, AiRequestPropagator,
                                       LocalReplier) override {
    ASSIGN_OR_CO_RETURN(AiRequestPtr req, co_await std::move(receive_request)());
    co_return absl::InternalError("intentional filter error");
  }
};

TEST_F(FilterManagerTest, FilterErrorPropagation) {
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-4"}});

  std::vector<AiFilterSharedPtr> filters;
  filters.push_back(std::make_unique<TestErrorFilter>());

  FilterManager manager(std::move(filters));

  absl::Status status;
  bool completed = false;
  manager.startRequest(std::move(doc), &writer_, *dispatcher_, stream_info_,
                       [&status, &completed](absl::Status s) {
                         status = std::move(s);
                         completed = true;
                       });

  drain();
  EXPECT_TRUE(completed);
  EXPECT_THAT(status, HasStatusCode(absl::StatusCode::kInternal));
}

class TestBypassFilter : public AiFilter {
public:
  Coroutine::Task<absl::Status> decode(AiRequestReceiver, AiRequestPropagator,
                                       LocalReplier) override {
    // Early returns without calling receive_request or propagate_request or reply_locally
    co_return absl::OkStatus();
  }
};

TEST_F(FilterManagerTest, FilterBypassEarlyReturnPassesThrough) {
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-3.5"}});

  std::vector<AiFilterSharedPtr> filters;
  // Filter 0 bypasses itself
  filters.push_back(std::make_unique<TestBypassFilter>());
  // Filter 1 still receives and modifies the request
  filters.push_back(std::make_unique<TestMutationFilter>("gpt-4-turbo"));

  FilterManager manager(std::move(filters));

  absl::Status status;
  bool completed = false;
  manager.startRequest(std::move(doc), &writer_, *dispatcher_, stream_info_,
                       [&status, &completed](absl::Status s) {
                         status = std::move(s);
                         completed = true;
                       });

  drain();
  EXPECT_TRUE(completed);
  ASSERT_OK(status);

  auto parsed = nlohmann::json::parse(bridge_.injected_.toString());
  EXPECT_EQ(parsed["model"], "gpt-4-turbo");
}

class TestDropFilter : public AiFilter {
public:
  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request, AiRequestPropagator,
                                       LocalReplier) override {
    // Receives request but never propagates or sends local reply
    ASSIGN_OR_CO_RETURN(AiRequestPtr req, co_await std::move(receive_request)());
    co_return absl::OkStatus();
  }
};

TEST_F(FilterManagerTest, FilterConsumedWithoutPropagationFails) {
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-4"}});

  std::vector<AiFilterSharedPtr> filters;
  filters.push_back(std::make_unique<TestDropFilter>());

  FilterManager manager(std::move(filters));

  absl::Status status;
  bool completed = false;
  manager.startRequest(std::move(doc), &writer_, *dispatcher_, stream_info_,
                       [&status, &completed](absl::Status s) {
                         status = std::move(s);
                         completed = true;
                       });

  drain();
  EXPECT_TRUE(completed);
  EXPECT_THAT(status, HasStatusCode(absl::StatusCode::kInternal));
}

class TestLocalReplyFilter : public AiFilter {
public:
  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request, AiRequestPropagator,
                                       LocalReplier reply_locally) override {
    ASSIGN_OR_CO_RETURN(AiRequestPtr req, co_await std::move(receive_request)());
    std::move(reply_locally)(Http::Code::Unauthorized, "access denied by auth filter");
    co_return absl::OkStatus();
  }
};

TEST_F(FilterManagerTest, FilterLocalReply) {
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-4"}});

  Http::Code local_reply_code = Http::Code::OK;
  std::string local_reply_details;

  std::vector<AiFilterSharedPtr> filters;
  filters.push_back(std::make_unique<TestLocalReplyFilter>());

  FilterManager manager(std::move(filters));

  absl::Status status;
  bool completed = false;
  manager.startRequest(
      std::move(doc), &writer_, *dispatcher_, stream_info_,
      [&status, &completed](absl::Status s) {
        status = std::move(s);
        completed = true;
      },
      /*request_headers=*/nullptr,
      [&local_reply_code, &local_reply_details](Http::Code code, std::string details) {
        local_reply_code = code;
        local_reply_details = std::move(details);
      });

  drain();
  EXPECT_TRUE(completed);
  EXPECT_THAT(status, HasStatusCode(absl::StatusCode::kCancelled));
  EXPECT_EQ(local_reply_code, Http::Code::Unauthorized);
  EXPECT_EQ(local_reply_details, "access denied by auth filter");
}

TEST_F(FilterManagerTest, FilterErrorTriggersLocalReply) {
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-4"}});

  Http::Code local_reply_code = Http::Code::OK;
  std::string local_reply_details;

  std::vector<AiFilterSharedPtr> filters;
  filters.push_back(std::make_unique<TestErrorFilter>());

  FilterManager manager(std::move(filters));

  absl::Status status;
  bool completed = false;
  manager.startRequest(
      std::move(doc), &writer_, *dispatcher_, stream_info_,
      [&status, &completed](absl::Status s) {
        status = std::move(s);
        completed = true;
      },
      /*request_headers=*/nullptr,
      [&local_reply_code, &local_reply_details](Http::Code code, std::string details) {
        local_reply_code = code;
        local_reply_details = std::move(details);
      });

  drain();
  EXPECT_TRUE(completed);
  EXPECT_THAT(status, HasStatusCode(absl::StatusCode::kInternal));
  EXPECT_EQ(local_reply_code, Http::Code::BadGateway);
  EXPECT_EQ(local_reply_details, "intentional filter error");
}

TEST_F(FilterManagerTest, FilterLocalReplyWithoutLocalReplyFnInvokesCompletionWithCancelled) {
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-4"}});

  std::vector<AiFilterSharedPtr> filters;
  filters.push_back(std::make_unique<TestLocalReplyFilter>());

  FilterManager manager(std::move(filters));

  absl::Status status;
  bool completed = false;
  manager.startRequest(
      std::move(doc), &writer_, *dispatcher_, stream_info_,
      [&status, &completed](absl::Status s) {
        status = std::move(s);
        completed = true;
      },
      /*request_headers=*/nullptr, /*local_reply_fn=*/nullptr);

  drain();
  EXPECT_TRUE(completed);
  EXPECT_THAT(status, HasStatusCode(absl::StatusCode::kCancelled));
}

class TestImmediateErrorFilter : public AiFilter {
public:
  Coroutine::Task<absl::Status> decode(AiRequestReceiver, AiRequestPropagator,
                                       LocalReplier) override {
    co_return absl::InternalError("synchronous filter startup error");
  }
};

class TestCountingFilter : public AiFilter {
public:
  explicit TestCountingFilter(int& start_count) : start_count_(start_count) {}

  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                       AiRequestPropagator propagate_request,
                                       LocalReplier) override {
    ++start_count_;
    ASSIGN_OR_CO_RETURN(AiRequestPtr req, co_await std::move(receive_request)());
    co_return co_await std::move(propagate_request)(std::move(req));
  }

private:
  int& start_count_;
};

class TestImmediateLocalReplyFilter : public AiFilter {
public:
  Coroutine::Task<absl::Status> decode(AiRequestReceiver, AiRequestPropagator,
                                       LocalReplier reply_locally) override {
    std::move(reply_locally)(Http::Code::Unauthorized, "synchronous auth rejection");
    co_return absl::OkStatus();
  }
};

TEST_F(FilterManagerTest, SynchronousFilterErrorStopsSubsequentFilterLaunches) {
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-4"}});

  int filter2_started = 0;
  std::vector<AiFilterSharedPtr> filters;
  filters.push_back(std::make_unique<TestImmediateErrorFilter>());
  filters.push_back(std::make_unique<TestCountingFilter>(filter2_started));

  FilterManager manager(std::move(filters));

  absl::Status status;
  bool completed = false;
  manager.startRequest(std::move(doc), &writer_, *dispatcher_, stream_info_,
                       [&status, &completed](absl::Status s) {
                         status = std::move(s);
                         completed = true;
                       });

  drain();
  EXPECT_TRUE(completed);
  EXPECT_THAT(status, HasStatusCode(absl::StatusCode::kInternal));
  EXPECT_EQ(filter2_started, 0);
}

TEST_F(FilterManagerTest, SynchronousFilterLocalReplyStopsSubsequentFilterLaunches) {
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-4"}});

  Http::Code local_reply_code = Http::Code::OK;
  std::string local_reply_details;
  int filter2_started = 0;

  std::vector<AiFilterSharedPtr> filters;
  filters.push_back(std::make_unique<TestImmediateLocalReplyFilter>());
  filters.push_back(std::make_unique<TestCountingFilter>(filter2_started));

  FilterManager manager(std::move(filters));

  absl::Status status;
  bool completed = false;
  manager.startRequest(
      std::move(doc), &writer_, *dispatcher_, stream_info_,
      [&status, &completed](absl::Status s) {
        status = std::move(s);
        completed = true;
      },
      /*request_headers=*/nullptr,
      [&local_reply_code, &local_reply_details](Http::Code code, std::string details) {
        local_reply_code = code;
        local_reply_details = std::move(details);
      });

  drain();
  EXPECT_TRUE(completed);
  EXPECT_EQ(local_reply_code, Http::Code::Unauthorized);
  EXPECT_EQ(local_reply_details, "synchronous auth rejection");
  EXPECT_EQ(filter2_started, 0);
}

TEST_F(FilterManagerTest, CancelCancelsCoroutines) {
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-4"}});

  std::vector<AiFilterSharedPtr> filters;
  filters.push_back(std::make_unique<TestFieldAdderFilter>());

  auto manager = std::make_unique<FilterManager>(std::move(filters));
  manager->startRequest(std::move(doc), &writer_, *dispatcher_, stream_info_, [](absl::Status) {});

  manager->cancel();
  manager.reset();
}

TEST_F(FilterManagerTest, DestructWhileSuspendedIsSafe) {
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-4"}});

  class SuspendingFilter : public AiFilter {
  public:
    explicit SuspendingFilter(std::shared_ptr<Coroutine::AsyncQueue<bool>> queue)
        : queue_(std::move(queue)) {}

    Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                         AiRequestPropagator propagate_request,
                                         LocalReplier reply_locally) override {
      // Wait on an external suspension point (e.g. async gRPC / queue).
      std::ignore = co_await queue_->pop();

      // Manager is destructed during the above suspension point.
      // Calling receive_request should now safely return CancelledError without UAF.
      auto req_or = co_await std::move(receive_request)();
      EXPECT_THAT(req_or.status(), HasStatusCode(absl::StatusCode::kCancelled));

      // Calling propagate_request should also safely return CancelledError.
      auto status =
          co_await std::move(propagate_request)(std::make_unique<AiRequest>(JsonWithExtBuf()));
      EXPECT_THAT(status, HasStatusCode(absl::StatusCode::kCancelled));

      // Calling reply_locally should safely no-op without crashing.
      std::move(reply_locally)(Http::Code::Unauthorized, "too late");

      co_return absl::OkStatus();
    }

  private:
    std::shared_ptr<Coroutine::AsyncQueue<bool>> queue_;
  };

  auto queue = std::make_shared<Coroutine::AsyncQueue<bool>>(1);
  std::vector<AiFilterSharedPtr> filters;
  filters.push_back(std::make_unique<SuspendingFilter>(queue));

  auto manager = std::make_unique<FilterManager>(std::move(filters));

  bool completed = false;
  manager->startRequest(std::move(doc), &writer_, *dispatcher_, stream_info_,
                        [&completed](absl::Status) { completed = true; });
  drain();

  // Destruct the manager while the filter is still suspended in queue_->pop().
  manager.reset();

  // Now resume the suspended filter coroutine.
  queue->tryPush(true);
  drain();
}

TEST_F(FilterManagerTest, InvalidReceiverAndPropagatorInvocation) {
  AiRequestReceiver empty_receiver(nullptr);
  EXPECT_FALSE(empty_receiver.valid());

  AiRequestPropagator empty_propagator(nullptr);
  EXPECT_FALSE(empty_propagator.valid());

  auto executor = std::make_shared<Coroutine::DispatcherExecutor>(*dispatcher_);

  EXPECT_ENVOY_BUG(
      {
        auto test_coro = []() -> Coroutine::Task<absl::Status> {
          AiRequestReceiver r(nullptr);
          std::ignore = co_await std::move(r)();
          co_return absl::OkStatus();
        };
        auto handle =
            Coroutine::launch(test_coro(), executor, [](auto) {}, Coroutine::StartMode::Inline);
      },
      "AiRequestReceiver invoked on an invalid or already moved instance");

  EXPECT_ENVOY_BUG(
      {
        auto test_coro = []() -> Coroutine::Task<absl::Status> {
          AiRequestPropagator p(nullptr);
          std::ignore = co_await std::move(p)(nullptr);
          co_return absl::OkStatus();
        };
        auto handle =
            Coroutine::launch(test_coro(), executor, [](auto) {}, Coroutine::StartMode::Inline);
      },
      "AiRequestPropagator invoked on an invalid or already moved instance");

  EXPECT_ENVOY_BUG(
      {
        auto test_coro = []() -> Coroutine::Task<absl::Status> {
          AiRequestReceiver r2([]() -> Coroutine::Task<absl::StatusOr<AiRequestPtr>> {
            co_return std::make_unique<AiRequest>(JsonWithExtBuf());
          });
          EXPECT_TRUE(r2.valid());
          auto res2 = co_await std::move(r2)();
          EXPECT_TRUE(res2.ok());
          EXPECT_FALSE(r2.valid());
          std::ignore = co_await std::move(r2)();
          co_return absl::OkStatus();
        };
        auto handle =
            Coroutine::launch(test_coro(), executor, [](auto) {}, Coroutine::StartMode::Inline);
      },
      "AiRequestReceiver invoked on an invalid or already moved instance");

  EXPECT_ENVOY_BUG(
      {
        auto test_coro = []() -> Coroutine::Task<absl::Status> {
          AiRequestPropagator p2(
              [](AiRequestPtr) -> Coroutine::Task<absl::Status> { co_return absl::OkStatus(); });
          EXPECT_TRUE(p2.valid());
          auto status2 = co_await std::move(p2)(std::make_unique<AiRequest>(JsonWithExtBuf()));
          EXPECT_TRUE(status2.ok());
          EXPECT_FALSE(p2.valid());
          std::ignore = co_await std::move(p2)(std::make_unique<AiRequest>(JsonWithExtBuf()));
          co_return absl::OkStatus();
        };
        auto handle =
            Coroutine::launch(test_coro(), executor, [](auto) {}, Coroutine::StartMode::Inline);
      },
      "AiRequestPropagator invoked on an invalid or already moved instance");
}

class TestNullPropagatorFilter : public AiFilter {
public:
  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                       AiRequestPropagator propagate_request,
                                       LocalReplier) override {
    ASSIGN_OR_CO_RETURN(AiRequestPtr req, co_await std::move(receive_request)());
    co_return co_await std::move(propagate_request)(nullptr);
  }
};

TEST_F(FilterManagerTest, FilterNullPropagationFails) {
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-4"}});

  std::vector<AiFilterSharedPtr> filters;
  filters.push_back(std::make_unique<TestNullPropagatorFilter>());

  FilterManager manager(std::move(filters));

  EXPECT_ENVOY_BUG(
      {
        absl::Status status;
        bool completed = false;
        manager.startRequest(std::move(doc), &writer_, *dispatcher_, stream_info_,
                             [&status, &completed](absl::Status s) {
                               status = std::move(s);
                               completed = true;
                             });
        drain();
        EXPECT_TRUE(completed);
        EXPECT_THAT(status, HasStatusCode(absl::StatusCode::kInvalidArgument));
      },
      "cannot propagate null AiRequestPtr");
}

TEST_F(FilterManagerTest, SetsContentLengthOnRequestHeaders) {
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-4"}});

  Http::TestRequestHeaderMapImpl headers{
      {":method", "POST"}, {":path", "/chat/completions"}, {"content-length", "1000"}};

  std::vector<AiFilterSharedPtr> filters;
  FilterManager manager(std::move(filters));

  absl::Status status;
  bool completed = false;
  manager.startRequest(
      std::move(doc), &writer_, *dispatcher_, stream_info_,
      [&status, &completed](absl::Status s) {
        status = std::move(s);
        completed = true;
      },
      &headers);

  drain();
  EXPECT_TRUE(completed);
  ASSERT_OK(status);

  std::string output = bridge_.injected_.toString();
  EXPECT_EQ(headers.getContentLengthValue(), absl::StrCat(output.size()));
}

TEST_F(FilterManagerTest, SetsContentLengthOnRequestHeadersAfterMutation) {
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-3.5"}});

  Http::TestRequestHeaderMapImpl headers{
      {":method", "POST"}, {":path", "/chat/completions"}, {"content-length", "10"}};

  std::vector<AiFilterSharedPtr> filters;
  filters.push_back(std::make_unique<TestMutationFilter>("gpt-4-turbo-extra-long"));

  FilterManager manager(std::move(filters));

  absl::Status status;
  bool completed = false;
  manager.startRequest(
      std::move(doc), &writer_, *dispatcher_, stream_info_,
      [&status, &completed](absl::Status s) {
        status = std::move(s);
        completed = true;
      },
      &headers);

  drain();
  EXPECT_TRUE(completed);
  ASSERT_OK(status);

  std::string output = bridge_.injected_.toString();
  EXPECT_EQ(headers.getContentLengthValue(), absl::StrCat(output.size()));
}

// Receives the request and passes it on without editing it.
class ReadOnlyFilter : public AiFilter {
public:
  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                       AiRequestPropagator propagate_request,
                                       LocalReplier) override {
    ASSIGN_OR_CO_RETURN(AiRequestPtr req, co_await std::move(receive_request)());
    EXPECT_EQ(req->json()["model"], "gpt-4");
    co_return co_await std::move(propagate_request)(std::move(req));
  }
};

class FilterManagerReserializationTest : public FilterManagerTest {
public:
  // Key order, spacing and number formatting that re-serialization does not reproduce.
  static constexpr absl::string_view kReceived =
      "{ \"model\" : \"gpt-4\",\n  \"z\": 1, \"a\": 2.50 }";

  // Buffers the body as the AI Protocol Manager does before parsing it.
  JsonWithExtBuf receive() {
    auto buffer_manager = std::make_unique<IngestionBufferManager>(IngestionBufferManager::Config{},
                                                                   factory_, bridge_);
    Buffer::OwnedImpl data(kReceived);
    buffer_manager->onData(data);
    buffer_manager->endStream();
    JsonWithExtBuf doc;
    doc.setJson(nlohmann::json::parse(kReceived));
    doc.setPayloadReader(IngestionBufferManager::exportPayloadReader(std::move(buffer_manager)));
    return doc;
  }

  absl::Status run(AiFilterSharedPtr filter, bool always_serialize) {
    std::vector<AiFilterSharedPtr> filters;
    filters.push_back(std::move(filter));
    FilterManager manager(std::move(filters));
    absl::Status status = absl::UnknownError("request did not complete");
    JsonWithExtBuf doc = receive();
    manager.startRequest(
        std::move(doc), &writer_, *dispatcher_, stream_info_,
        [&status](absl::Status s) { status = std::move(s); }, &headers_,
        /*local_reply_fn=*/nullptr, always_serialize);
    drain();
    return status;
  }

  Http::TestRequestHeaderMapImpl headers_{{":method", "POST"},
                                          {":path", "/chat/completions"},
                                          {"content-length", absl::StrCat(kReceived.size())}};
};

TEST_F(FilterManagerReserializationTest, SerializesByDefault) {
  ASSERT_OK(run(std::make_unique<ReadOnlyFilter>(), /*always_serialize=*/true));

  const std::string output = bridge_.injected_.toString();
  EXPECT_NE(output, kReceived);
  EXPECT_EQ(nlohmann::json::parse(output), nlohmann::json::parse(kReceived));
  EXPECT_EQ(headers_.getContentLengthValue(), absl::StrCat(output.size()));
}

TEST_F(FilterManagerReserializationTest, DisabledForwardsTheReceivedBody) {
  ASSERT_OK(run(std::make_unique<ReadOnlyFilter>(), /*always_serialize=*/false));

  EXPECT_EQ(bridge_.injected_.toString(), kReceived);
  EXPECT_EQ(headers_.getContentLengthValue(), absl::StrCat(kReceived.size()));
  auto* fs = stream_info_.filterState()->getDataReadOnly<APMRequestPayloadIndex>(
      APMRequestPayloadIndex::kFilterStateKey);
  ASSERT_NE(fs, nullptr);
  EXPECT_EQ(fs->index().json()["model"], "gpt-4");
  EXPECT_EQ(fs->index().payloadReader(), nullptr);
}

TEST_F(FilterManagerReserializationTest, DisabledDoesNotSendFilterEdits) {
  ASSERT_OK(run(std::make_unique<TestMutationFilter>("gpt-4-turbo"), /*always_serialize=*/false));

  EXPECT_EQ(bridge_.injected_.toString(), kReceived);
}

TEST_F(FilterManagerReserializationTest, DisabledWithoutPayloadReaderFails) {
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json::parse(kReceived));

  std::vector<AiFilterSharedPtr> filters;
  FilterManager manager(std::move(filters));
  absl::Status status = absl::OkStatus();
  bool completed = false;
  manager.startRequest(
      std::move(doc), &writer_, *dispatcher_, stream_info_,
      [&status, &completed](absl::Status s) {
        status = std::move(s);
        completed = true;
      },
      &headers_, /*local_reply_fn=*/nullptr, /*always_serialize=*/false);
  drain();
  EXPECT_TRUE(completed);
  EXPECT_THAT(status, HasStatusCode(absl::StatusCode::kInternal));
}

TEST_F(FilterManagerTest, DoesNotSetContentLengthWhenNotPreviouslyPresent) {
  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-4"}});

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {":path", "/chat/completions"}};

  std::vector<AiFilterSharedPtr> filters;
  FilterManager manager(std::move(filters));

  absl::Status status;
  bool completed = false;
  manager.startRequest(
      std::move(doc), &writer_, *dispatcher_, stream_info_,
      [&status, &completed](absl::Status s) {
        status = std::move(s);
        completed = true;
      },
      &headers);

  drain();
  EXPECT_TRUE(completed);
  ASSERT_OK(status);

  EXPECT_EQ(headers.ContentLength(), nullptr);
}

// Suspends after propagating, so its coroutine resumes only after the manager is gone.
class OutlivingFilter : public AiFilter {
public:
  OutlivingFilter(std::shared_ptr<Coroutine::AsyncQueue<int>> queue, int& seen, bool& destroyed)
      : queue_(std::move(queue)), seen_(seen), destroyed_(destroyed) {}
  ~OutlivingFilter() override { destroyed_ = true; }

  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                       AiRequestPropagator propagate_request,
                                       LocalReplier) override {
    ASSIGN_OR_CO_RETURN(AiRequestPtr req, co_await std::move(receive_request)());
    CO_RETURN_IF_ERROR(co_await std::move(propagate_request)(std::move(req)));
    ASSIGN_OR_CO_RETURN(std::optional<int> value, co_await queue_->pop());
    seen_ = value.value_or(-1);
    co_return absl::OkStatus();
  }

private:
  std::shared_ptr<Coroutine::AsyncQueue<int>> queue_;
  int& seen_;
  bool& destroyed_;
};

TEST_F(FilterManagerTest, FilterOutlivesManagerUntilItsCoroutineCompletes) {
  auto queue = std::make_shared<Coroutine::AsyncQueue<int>>(/*max_size=*/1);
  int seen = 0;
  bool destroyed = false;

  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{{"model", "gpt-4"}});
  std::vector<AiFilterSharedPtr> filters;
  filters.push_back(std::make_shared<OutlivingFilter>(queue, seen, destroyed));
  auto manager = std::make_unique<FilterManager>(std::move(filters));
  bool completed = false;
  manager->startRequest(std::move(doc), &writer_, *dispatcher_, stream_info_,
                        [&completed](absl::Status s) { completed = s.ok(); });
  drain();
  ASSERT_TRUE(completed);

  manager.reset();
  EXPECT_FALSE(destroyed);

  ASSERT_TRUE(queue->tryPush(7));
  drain();
  EXPECT_EQ(seen, 7);
  EXPECT_TRUE(destroyed);
}

class BidirectionalTracingFilter : public AiFilter {
public:
  BidirectionalTracingFilter(std::string name, std::vector<std::string>& trace)
      : name_(std::move(name)), trace_(trace) {}

  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                       AiRequestPropagator propagate_request,
                                       LocalReplier) override {
    ASSIGN_OR_CO_RETURN(AiRequestPtr req, co_await std::move(receive_request)());
    trace_.push_back("decode:" + name_);
    seen_request_model_ = req->json()["model"].get<std::string>();
    co_return co_await std::move(propagate_request)(std::move(req));
  }

  Coroutine::Task<absl::Status> encodeSSE(SseStreamReceiver receive,
                                          SseStreamPropagator propagate) override {
    while (true) {
      ASSIGN_OR_CO_RETURN(auto event, co_await receive());
      if (!event.has_value()) {
        co_return absl::OkStatus();
      }
      trace_.push_back("encode:" + name_);
      if ((*event)->is_json()) {
        (*event)->json().json()[name_ + "_saw_model"] = seen_request_model_;
      }
      CO_RETURN_IF_ERROR(co_await propagate(std::move(*event)));
    }
  }

private:
  std::string name_;
  std::vector<std::string>& trace_;
  std::string seen_request_model_;
};

TEST_F(FilterManagerTest, RequestAndResponseShareFilterInstancesInReverseOrder) {
  std::vector<std::string> trace;
  std::vector<AiFilterSharedPtr> filters;
  filters.push_back(std::make_shared<BidirectionalTracingFilter>("A", trace));
  filters.push_back(std::make_shared<BidirectionalTracingFilter>("B", trace));

  FilterManager manager(std::move(filters));

  JsonWithExtBuf req_doc;
  req_doc.setJson(nlohmann::json{{"model", "gpt-4"}});
  bool req_completed = false;
  manager.startRequest(std::move(req_doc), &writer_, *dispatcher_, stream_info_,
                       [&req_completed](absl::Status s) { req_completed = s.ok(); });
  drain();
  ASSERT_TRUE(req_completed);
  EXPECT_EQ(trace, (std::vector<std::string>{"decode:A", "decode:B"}));

  FakeBridge resp_bridge(*dispatcher_);
  ChainWriter resp_out_writer(resp_bridge);
  bool resp_completed = false;
  manager.startSseResponse(factory_, resp_bridge, resp_out_writer,
                           [&resp_completed](absl::Status s) { resp_completed = s.ok(); });

  Buffer::OwnedImpl sse_input;
  sse_input.add("data: {\"ok\":true}\n\n");
  manager.onResponseData(sse_input, /*end_stream=*/true);
  drain();
  ASSERT_TRUE(resp_completed);

  EXPECT_EQ(trace, (std::vector<std::string>{"decode:A", "decode:B", "encode:B", "encode:A"}));
  const std::string resp_output = resp_bridge.injected_.toString();
  const nlohmann::json parsed_resp =
      nlohmann::json::parse(resp_output.substr(6, resp_output.size() - 8));
  EXPECT_EQ(parsed_resp["A_saw_model"], "gpt-4");
  EXPECT_EQ(parsed_resp["B_saw_model"], "gpt-4");
}

class RequestOnlyFilter : public AiFilter {
public:
  explicit RequestOnlyFilter(std::vector<std::string>& trace) : trace_(trace) {}

  bool handlesResponse() const override { return false; }

  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                       AiRequestPropagator propagate_request,
                                       LocalReplier) override {
    ASSIGN_OR_CO_RETURN(AiRequestPtr req, co_await std::move(receive_request)());
    trace_.push_back("decode:request_only");
    co_return co_await std::move(propagate_request)(std::move(req));
  }

  Coroutine::Task<absl::Status> encodeSSE(SseStreamReceiver, SseStreamPropagator) override {
    trace_.push_back("encode:request_only_should_not_run");
    co_return absl::InternalError("request-only filter should not be invoked on response");
  }

private:
  std::vector<std::string>& trace_;
};

TEST_F(FilterManagerTest, HasResponseFiltersReflectsChainAndSkipsRequestOnlyOnResponse) {
  {
    FilterManager empty_manager({});
    EXPECT_FALSE(empty_manager.hasResponseFilters());
  }
  {
    std::vector<std::string> trace;
    FilterManager request_only_manager({std::make_shared<RequestOnlyFilter>(trace)});
    EXPECT_FALSE(request_only_manager.hasResponseFilters());
  }
  {
    std::vector<std::string> trace;
    FilterManager mixed_manager({std::make_shared<RequestOnlyFilter>(trace),
                                 std::make_shared<BidirectionalTracingFilter>("B", trace)});
    EXPECT_TRUE(mixed_manager.hasResponseFilters());

    JsonWithExtBuf req_doc;
    req_doc.setJson(nlohmann::json{{"model", "gpt-4"}});
    bool req_completed = false;
    mixed_manager.startRequest(std::move(req_doc), &writer_, *dispatcher_, stream_info_,
                               [&req_completed](absl::Status s) { req_completed = s.ok(); });
    drain();
    ASSERT_TRUE(req_completed);

    FakeBridge resp_bridge(*dispatcher_);
    ChainWriter resp_writer(resp_bridge);
    bool resp_completed = false;
    mixed_manager.startSseResponse(factory_, resp_bridge, resp_writer,
                                   [&resp_completed](absl::Status s) { resp_completed = s.ok(); });

    Buffer::OwnedImpl sse_input;
    sse_input.add("data: {\"ok\":true}\n\n");
    mixed_manager.onResponseData(sse_input, /*end_stream=*/true);
    drain();
    ASSERT_TRUE(resp_completed);

    EXPECT_EQ(trace, (std::vector<std::string>{"decode:request_only", "decode:B", "encode:B"}));
  }
}

TEST_F(FilterManagerTest, ExternalRefRequestSerializesAfterIngestBufferManagerDestroyed) {
  const std::string prompt = "Long offloaded prompt body that outlives the IngestionBufferManager.";
  PayloadReaderSharedPtr reader;
  {
    auto ingest_bm = std::make_unique<IngestionBufferManager>(IngestionBufferManager::Config{},
                                                              factory_, bridge_);
    Buffer::OwnedImpl prompt_buf(prompt);
    ingest_bm->onData(prompt_buf);
    ingest_bm->endStream();
    drain();
    reader = IngestionBufferManager::exportPayloadReader(std::move(ingest_bm));
  }

  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{
      {"model", "gpt-3.5"},
      {"prompt", JsonWithExtBuf::makeExternalRef({0, prompt.size()})},
  });
  doc.setPayloadReader(reader);

  std::vector<AiFilterSharedPtr> filters;
  filters.push_back(std::make_unique<TestMutationFilter>("gpt-4o"));
  FilterManager manager(std::move(filters));

  absl::Status status;
  bool completed = false;
  manager.startRequest(std::move(doc), &writer_, *dispatcher_, stream_info_,
                       [&status, &completed](absl::Status s) {
                         status = std::move(s);
                         completed = true;
                       });
  drain();
  EXPECT_TRUE(completed);
  ASSERT_OK(status);

  // Neither FilterManager nor `APMRequestPayloadIndex` retains a reference to PayloadReader once
  // request serialization finishes.
  EXPECT_EQ(reader.use_count(), 1);

  const auto parsed = nlohmann::json::parse(bridge_.injected_.toString());
  EXPECT_EQ(parsed["model"], "gpt-4o");
  EXPECT_EQ(parsed["prompt"], prompt);
}

TEST_F(FilterManagerTest, ReplacementAiRequestInheritsOriginalPayloadReader) {
  class ReplacingFilter : public AiFilter {
  public:
    Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                         AiRequestPropagator propagate_request,
                                         LocalReplier) override {
      ASSIGN_OR_CO_RETURN(AiRequestPtr req, co_await std::move(receive_request)());
      // Build a brand-new JsonWithExtBuf carrying the ExternalRef node without setting
      // payloadReader(); RequestFilterManager should inherit the original request's reader.
      JsonWithExtBuf replacement;
      replacement.setJson(nlohmann::json{
          {"model", "gpt-4o"},
          {"prompt", req->json()["prompt"]},
      });
      co_return co_await std::move(propagate_request)(
          std::make_unique<AiRequest>(std::move(replacement), req->protocol()));
    }
  };

  const std::string prompt = "offloaded prompt preserved across AiRequest replacement";
  Buffer::OwnedImpl prompt_buf(prompt);
  PayloadReaderSharedPtr reader = PayloadReader::fromInMemory(prompt_buf);

  JsonWithExtBuf doc;
  doc.setJson(nlohmann::json{
      {"model", "gpt-3.5"},
      {"prompt", JsonWithExtBuf::makeExternalRef({0, prompt.size()})},
  });
  doc.setPayloadReader(reader);

  std::vector<AiFilterSharedPtr> filters;
  filters.push_back(std::make_unique<ReplacingFilter>());
  FilterManager manager(std::move(filters));

  absl::Status status;
  bool completed = false;
  manager.startRequest(std::move(doc), &writer_, *dispatcher_, stream_info_,
                       [&status, &completed](absl::Status s) {
                         status = std::move(s);
                         completed = true;
                       });
  drain();
  EXPECT_TRUE(completed);
  ASSERT_OK(status);
  EXPECT_EQ(reader.use_count(), 1);

  const auto parsed = nlohmann::json::parse(bridge_.injected_.toString());
  EXPECT_EQ(parsed["model"], "gpt-4o");
  EXPECT_EQ(parsed["prompt"], prompt);
}

} // namespace
} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
