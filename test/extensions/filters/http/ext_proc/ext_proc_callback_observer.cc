#include "test/extensions/filters/http/ext_proc/ext_proc_callback_observer.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "envoy/grpc/async_client.h"
#include "envoy/grpc/async_client_manager.h"

#include "source/common/upstream/cluster_manager_impl.h"

#include "test/common/upstream/test_cluster_manager.h"
#include "test/integration/fake_upstream.h"
#include "test/test_common/utility.h"

#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace ExternalProcessing {
namespace {

using envoy::service::ext_proc::v3::ProcessingResponse;

enum class ProcessingEvent { InitialMetadata, Message, StreamDeleted };

// Records completed processing callbacks and gRPC stream deletion. Waits leave simulated time fixed
// while the Envoy worker or Google gRPC completion thread handles real network I/O.
class ProcessingEventObserver {
public:
  std::string newStreamId() {
    absl::MutexLock lock(&mutex_);
    return std::to_string(next_stream_id_++);
  }

  size_t checkpoint() {
    absl::MutexLock lock(&mutex_);
    return completed_events_.size();
  }

  bool streamDeleted(const std::string& stream_id) {
    absl::MutexLock lock(&mutex_);
    return std::any_of(completed_events_.begin(), completed_events_.end(),
                       [&](const RecordedEvent& recorded) {
                         return recorded.stream_id == stream_id &&
                                recorded.event == ProcessingEvent::StreamDeleted;
                       });
  }

  void complete(const std::string& stream_id, ProcessingEvent event,
                std::optional<ProcessingResponse> response = std::nullopt) {
    absl::MutexLock lock(&mutex_);
    completed_events_.push_back({stream_id, event, std::move(response)});
  }

  bool waitFor(const std::string& stream_id, ProcessingEvent event,
               const ProcessingResponse* response, size_t first_event) {
    const auto matches = [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
      return std::any_of(
          completed_events_.begin() + first_event, completed_events_.end(),
          [&](const RecordedEvent& recorded) {
            return recorded.stream_id == stream_id && recorded.event == event &&
                   (!response ||
                    (recorded.response && TestUtility::protoEqual(*recorded.response, *response)));
          });
    };
    absl::MutexLock lock(&mutex_);
    return mutex_.AwaitWithTimeout(absl::Condition(&matches),
                                   absl::FromChrono(TestUtility::DefaultTimeout));
  }

private:
  struct RecordedEvent {
    std::string stream_id;
    ProcessingEvent event;
    std::optional<ProcessingResponse> response;
  };

  absl::Mutex mutex_;
  uint64_t next_stream_id_ ABSL_GUARDED_BY(mutex_) = 0;
  std::vector<RecordedEvent> completed_events_ ABSL_GUARDED_BY(mutex_);
};

class ObservedGrpcCallbacks : public Grpc::RawAsyncStreamCallbacks {
public:
  ObservedGrpcCallbacks(Grpc::RawAsyncStreamCallbacks& callbacks,
                        std::shared_ptr<ProcessingEventObserver> observer)
      : callbacks_(callbacks), stream_id_(observer->newStreamId()), observer_(std::move(observer)) {
  }

  void onCreateInitialMetadata(Http::RequestHeaderMap& metadata) override {
    callbacks_.onCreateInitialMetadata(metadata);
    metadata.setCopy(Http::LowerCaseString("x-ext-proc-test-stream-id"), stream_id_);
  }
  void onReceiveInitialMetadata(Http::ResponseHeaderMapPtr&& metadata) override {
    auto observer = observer_;
    const auto stream_id = stream_id_;
    callbacks_.onReceiveInitialMetadata(std::move(metadata));
    observer->complete(stream_id, ProcessingEvent::InitialMetadata);
  }
  bool onReceiveMessageRaw(Buffer::InstancePtr&& message) override {
    auto observer = observer_;
    const auto stream_id = stream_id_;
    ProcessingResponse response;
    const bool parsed = response.ParseFromString(message->toString());
    const bool accepted = callbacks_.onReceiveMessageRaw(std::move(message));
    if (parsed && accepted) {
      observer->complete(stream_id, ProcessingEvent::Message, std::move(response));
    }
    return accepted;
  }
  void onReceiveTrailingMetadata(Http::ResponseTrailerMapPtr&& metadata) override {
    callbacks_.onReceiveTrailingMetadata(std::move(metadata));
  }
  void onRemoteClose(Grpc::Status::GrpcStatus status, const std::string& message) override {
    callbacks_.onRemoteClose(status, message);
  }

  const std::string& streamId() const { return stream_id_; }

private:
  Grpc::RawAsyncStreamCallbacks& callbacks_;
  const std::string stream_id_;
  const std::shared_ptr<ProcessingEventObserver> observer_;
};

class ObservedGrpcClient : public Grpc::RawAsyncClient {
public:
  ObservedGrpcClient(Grpc::RawAsyncClientSharedPtr client,
                     std::shared_ptr<ProcessingEventObserver> observer)
      : client_(std::move(client)), observer_(std::move(observer)) {}

  Grpc::AsyncRequest* sendRaw(absl::string_view service, absl::string_view method,
                              Buffer::InstancePtr&& request,
                              Grpc::RawAsyncRequestCallbacks& callbacks, Tracing::Span& span,
                              const Http::AsyncClient::RequestOptions& options) override {
    return client_->sendRaw(service, method, std::move(request), callbacks, span, options);
  }
  Grpc::RawAsyncStream* startRaw(absl::string_view service, absl::string_view method,
                                 Grpc::RawAsyncStreamCallbacks& callbacks,
                                 const Http::AsyncClient::StreamOptions& options) override {
    // Other gRPC users of the server retain their original callbacks and stream options.
    if (service != "envoy.service.ext_proc.v3.ExternalProcessor" || method != "Process") {
      return client_->startRaw(service, method, callbacks, options);
    }
    callbacks_.push_back(std::make_unique<ObservedGrpcCallbacks>(callbacks, observer_));
    auto observed_options = options;
    // Graceful half-close detaches the processing callbacks, so onRemoteClose is not delivered
    // when the peer finishes that stream. Both real gRPC clients still invoke this deletion hook,
    // letting the test wait for transport cleanup before advancing time or releasing FakeStream.
    observed_options.setOnDeleteCallbacksForTestOnly(
        [observer = observer_, stream_id = callbacks_.back()->streamId(),
         original_callback = options.on_delete_callback_for_test_only] {
          if (original_callback) {
            original_callback();
          }
          observer->complete(stream_id, ProcessingEvent::StreamDeleted);
        });
    return client_->startRaw(service, method, *callbacks_.back(), observed_options);
  }
  absl::string_view destination() override { return client_->destination(); }

private:
  const Grpc::RawAsyncClientSharedPtr client_;
  const std::shared_ptr<ProcessingEventObserver> observer_;
  std::vector<std::unique_ptr<ObservedGrpcCallbacks>> callbacks_;
};

// Decorates the real manager after bootstrap configuration and before workers start. The normal
// ext_proc factory, FilterConfig, filter, and processor client are all used. Only ext_proc stream
// callbacks are observed, so tests can wait for responses without advancing simulated deadlines.
class ObservedAsyncClientManager : public Grpc::AsyncClientManager {
public:
  ObservedAsyncClientManager(Grpc::AsyncClientManagerPtr manager,
                             std::shared_ptr<ProcessingEventObserver> observer)
      : manager_(std::move(manager)), observer_(std::move(observer)) {}

  absl::StatusOr<Grpc::RawAsyncClientSharedPtr>
  getOrCreateRawAsyncClient(const envoy::config::core::v3::GrpcService& config, Stats::Scope& scope,
                            bool skip_cluster_check) override {
    return observe(manager_->getOrCreateRawAsyncClient(config, scope, skip_cluster_check));
  }

  absl::StatusOr<Grpc::RawAsyncClientSharedPtr>
  getOrCreateRawAsyncClientWithHashKey(const Grpc::GrpcServiceConfigWithHashKey& config,
                                       Stats::Scope& scope, bool skip_cluster_check) override {
    return observe(
        manager_->getOrCreateRawAsyncClientWithHashKey(config, scope, skip_cluster_check));
  }

  absl::StatusOr<Grpc::AsyncClientFactoryPtr>
  factoryForGrpcService(const envoy::config::core::v3::GrpcService& config, Stats::Scope& scope,
                        bool skip_cluster_check) override {
    return manager_->factoryForGrpcService(config, scope, skip_cluster_check);
  }

private:
  absl::StatusOr<Grpc::RawAsyncClientSharedPtr>
  observe(absl::StatusOr<Grpc::RawAsyncClientSharedPtr> client) {
    if (!client.ok()) {
      return client.status();
    }
    return std::make_shared<ObservedGrpcClient>(*client, observer_);
  }

  Grpc::AsyncClientManagerPtr manager_;
  const std::shared_ptr<ProcessingEventObserver> observer_;
};

} // namespace

class ExtProcCallbackObserver::Impl {
public:
  explicit Impl(TimeSource& time_source)
      : time_source_(time_source), events_(std::make_shared<ProcessingEventObserver>()) {}

  void install(Upstream::ClusterManager& manager) {
    auto& owned_manager = Upstream::TestClusterManagerImpl::grpcAsyncClientManagerForTest(
        dynamic_cast<Upstream::ClusterManagerImpl&>(manager));
    owned_manager = std::make_unique<ObservedAsyncClientManager>(std::move(owned_manager), events_);
  }

  testing::AssertionResult waitForEvent(FakeStream& stream, ProcessingEvent event,
                                        const std::function<void()>& action,
                                        const ProcessingResponse* response = nullptr) {
    // Correlate the callback with this exact stream, including per-route service overrides.
    const auto ids = stream.headers().get(Http::LowerCaseString("x-ext-proc-test-stream-id"));
    if (ids.size() != 1) {
      return testing::AssertionFailure()
             << "Expected one ext_proc test stream ID, got " << ids.size();
    }
    const std::string id(ids[0]->value().getStringView());
    // A reset or timer may already have deleted the client stream. Do not send trailers again:
    // FakeStream's encoder may no longer exist after the first successful finish.
    if (event == ProcessingEvent::StreamDeleted && events_->streamDeleted(id)) {
      return testing::AssertionSuccess();
    }
    // An identical response from an earlier action must not satisfy this wait. Keep deletion
    // events for all streams, including deletions completed before this action starts.
    const size_t first_event = event == ProcessingEvent::StreamDeleted ? 0 : events_->checkpoint();
    const auto before = time_source_.monotonicTime();
    action();
    if (!events_->waitFor(id, event, response, first_event)) {
      return testing::AssertionFailure()
             << "Timed out waiting for ext_proc "
             << (event == ProcessingEvent::StreamDeleted ? "stream deletion"
                                                         : "callback completion");
    }
    if (before != time_source_.monotonicTime()) {
      return testing::AssertionFailure()
             << "Simulated time advanced while waiting for ext_proc I/O";
    }
    return testing::AssertionSuccess();
  }

private:
  TimeSource& time_source_;
  std::shared_ptr<ProcessingEventObserver> events_;
};

ExtProcCallbackObserver::ExtProcCallbackObserver(TimeSource& time_source)
    : impl_(std::make_unique<Impl>(time_source)) {}

ExtProcCallbackObserver::~ExtProcCallbackObserver() = default;

void ExtProcCallbackObserver::install(Upstream::ClusterManager& manager) {
  impl_->install(manager);
}

testing::AssertionResult ExtProcCallbackObserver::sendResponse(FakeStream& stream,
                                                               const ProcessingResponse& response) {
  return impl_->waitForEvent(
      stream, ProcessingEvent::Message, [&] { stream.sendGrpcMessage(response); }, &response);
}

testing::AssertionResult ExtProcCallbackObserver::startStream(FakeStream& stream,
                                                              bool send_headers) {
  if (send_headers) {
    return impl_->waitForEvent(stream, ProcessingEvent::InitialMetadata,
                               [&] { stream.startGrpcStream(); });
  }
  stream.startGrpcStream(false);
  return testing::AssertionSuccess();
}

testing::AssertionResult ExtProcCallbackObserver::finishStream(FakeStream& stream,
                                                               Grpc::Status::GrpcStatus status) {
  return impl_->waitForEvent(stream, ProcessingEvent::StreamDeleted,
                             [&] { stream.finishGrpcStream(status); });
}

} // namespace ExternalProcessing
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
