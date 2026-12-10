#include "source/common/coroutine/http_client.h"

#include <deque>
#include <memory>
#include <optional>
#include <utility>

#include "envoy/event/dispatcher.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/assert.h"
#include "source/common/coroutine/leaf_awaitable.h"
#include "source/common/coroutine/status_macros.h"
#include "source/common/http/message_impl.h"
#include "source/common/http/utility.h"
#include "source/common/stream_info/stream_info_impl.h"

#include "absl/functional/any_invocable.h"

namespace Envoy {
namespace Coroutine {
namespace Http {

namespace {

// Matches `AsyncStreamImpl`'s default decoder buffer limit (64 KiB).
constexpr uint64_t kDefaultReadBufferLimit = 64 * 1024;

} // namespace

class StreamState : public Envoy::Http::AsyncClient::StreamCallbacks,
                    public Envoy::Http::SidestreamWatermarkCallbacks,
                    public std::enable_shared_from_this<StreamState> {
public:
  explicit StreamState(uint64_t read_buffer_high_watermark)
      : read_buffer_high_watermark_(read_buffer_high_watermark),
        read_buffer_low_watermark_(read_buffer_high_watermark / 2) {}

  ~StreamState() override = default;

  static absl::StatusOr<Stream> start(Envoy::Http::AsyncClient& async_client,
                                      const Envoy::Http::AsyncClient::StreamOptions& options) {
    ASSERT(async_client.dispatcher().isThreadSafe());
    auto state =
        std::make_shared<StreamState>(options.buffer_limit_.value_or(kDefaultReadBufferLimit));
    Envoy::Http::AsyncClient::Stream* stream = async_client.start(*state, options);
    if (stream == nullptr) {
      return absl::InvalidArgumentError("failed to start async HTTP stream");
    }
    state->attachStream(stream);
    return Stream{RequestHeadersSender(state), ResponseHeadersReader(state),
                  StreamInfoHandle(state)};
  }

  static absl::Status sendRequestMessage(RequestHeadersSender sender,
                                         Envoy::Http::RequestMessagePtr request) {
    auto state = std::move(sender.state_);
    ASSERT(state != nullptr);
    ASSERT(request != nullptr);
    ASSERT(!state->reset_ && !state->local_closed_ && !state->response_complete_);

    state->request_message_ = std::move(request);
    const bool has_body = state->request_message_->body().length() > 0;
    const bool has_trailers = state->request_message_->trailers() != nullptr;
    const bool headers_end_stream = !has_body && !has_trailers;

    state->stream_->streamInfo().setRequestHeaders(state->request_message_->headers());
    if (headers_end_stream) {
      state->local_closed_ = true;
    }
    state->stream_->sendHeaders(state->request_message_->headers(), headers_end_stream);

    if (!state->reset_ && !state->local_closed_ && !state->response_complete_ && has_body) {
      const bool data_end_stream = !has_trailers;
      if (data_end_stream) {
        state->local_closed_ = true;
      }
      state->stream_->sendData(state->request_message_->body(), data_end_stream);
    }

    if (!state->reset_ && !state->local_closed_ && !state->response_complete_ && has_trailers) {
      state->local_closed_ = true;
      state->stream_->sendTrailers(*state->request_message_->trailers());
    }

    if (state->reset_) {
      return absl::AbortedError("stream reset");
    }
    return absl::OkStatus();
  }

  void attachStream(Envoy::Http::AsyncClient::Stream* stream) {
    stream_ = stream;
    stream_->setWatermarkCallbacks(*this);
    // Rely on three `AsyncStreamImpl` lifecycle guarantees:
    // 1. `destructor_callback_` is destroyed after `router_` and `stream_info_`, so capturing
    //    `shared_from_this()` keeps `StreamState` (and stored request headers/trailers/message)
    //    alive across synchronous callback resumptions and router teardown.
    // 2. `onComplete()` is delivered only after `onHeaders()` and never after `onReset()`.
    // 3. `stream_->reset()` synchronously invokes `onReset()` and tears down the stream.
    stream_->setDestructorCallback([self = shared_from_this()]() { self->onStreamDestroyed(); });
  }

  void onStreamDestroyed() {
    ASSERT(stream_ != nullptr);
    if (stream_info_handle_count_ > 0) {
      StreamInfo::StreamInfo& live_info = stream_->streamInfo();
      auto copied = std::make_unique<StreamInfo::StreamInfoImpl>(
          std::nullopt, live_info.timeSource(), nullptr, nullptr);
      copied->setFrom(live_info, request_headers_.get());
      // Clear the non-owning parent stream info pointer so the snapshot cannot dangle if the
      // parent stream is destroyed before the caller drops `StreamInfoHandle`.
      copied->clearParentStreamInfo();
      copied_stream_info_ = std::move(copied);
    }
    // Keep `request_headers_`, `request_message_`, and `request_trailers_` alive until
    // `~StreamState()` runs (after `AsyncStreamImpl` destroys `router_` and `stream_info_`).
    stream_ = nullptr;
  }

  void resetIfActive() {
    if (!completed_ && !response_complete_ && !reset_ && stream_ != nullptr) {
      stream_->reset();
    }
  }

  const StreamInfo::StreamInfo& streamInfo() const {
    if (stream_ != nullptr) {
      return stream_->streamInfo();
    }
    ASSERT(copied_stream_info_ != nullptr);
    return *copied_stream_info_;
  }

  absl::Status resetError() const {
    if (response_body_over_limit_) {
      return absl::ResourceExhaustedError("response body exceeded maximum size");
    }
    return absl::AbortedError("stream reset");
  }

  void addQueuedResponseBytes(uint64_t bytes) {
    queued_response_bytes_ += bytes;
    if (read_buffer_high_watermark_ > 0 && !read_above_high_watermark_ &&
        queued_response_bytes_ >= read_buffer_high_watermark_) {
      read_above_high_watermark_ = true;
      if (downstream_watermark_callbacks_ != nullptr) {
        downstream_watermark_callbacks_->onAboveWriteBufferHighWatermark();
      }
    }
  }

  void removeQueuedResponseBytes(uint64_t bytes) {
    ASSERT(queued_response_bytes_ >= bytes);
    queued_response_bytes_ -= bytes;
    if (read_above_high_watermark_ && queued_response_bytes_ <= read_buffer_low_watermark_) {
      read_above_high_watermark_ = false;
      if (downstream_watermark_callbacks_ != nullptr) {
        downstream_watermark_callbacks_->onBelowWriteBufferLowWatermark();
      }
    }
  }

  void clearQueuedResponseData(bool notify_watermark) {
    data_queue_.clear();
    if (notify_watermark) {
      removeQueuedResponseBytes(queued_response_bytes_);
    } else {
      queued_response_bytes_ = 0;
      read_above_high_watermark_ = false;
    }
  }

  // Envoy::Http::AsyncClient::StreamCallbacks
  void onHeaders(Envoy::Http::ResponseHeaderMapPtr&& headers, bool end_stream) override {
    ASSERT(!reset_ && !completed_);
    ASSERT(stream_ != nullptr);
    if (headers != nullptr && !stream_->streamInfo().responseCode().has_value()) {
      if (const auto status = Envoy::Http::Utility::getResponseStatusOrNullopt(*headers);
          status.has_value()) {
        stream_->streamInfo().setResponseCode(static_cast<uint32_t>(*status));
      }
    }
    if (end_stream) {
      response_complete_ = true;
    }
    if (headers_waiter_) {
      auto cb = std::move(headers_waiter_);
      headers_waiter_ = nullptr;
      cb(std::move(headers));
    } else {
      response_headers_ = std::move(headers);
    }
  }

  void onData(Buffer::Instance& data, bool end_stream) override {
    ASSERT(!reset_ && !completed_);
    if (discarding_response_body_) {
      if (end_stream) {
        response_complete_ = true;
      }
      data.drain(data.length());
      if (end_stream && trailers_waiter_) {
        auto cb = std::move(trailers_waiter_);
        trailers_waiter_ = nullptr;
        cb(nullptr);
      }
      return;
    }

    const uint64_t chunk_len = data.length();
    if (max_response_body_size_.has_value() &&
        chunk_len > *max_response_body_size_ - total_received_response_bytes_) {
      data.drain(chunk_len);
      response_body_over_limit_ = true;
      clearQueuedResponseData(/*notify_watermark=*/false);
      ASSERT(stream_ != nullptr);
      stream_->reset();
      return;
    }

    total_received_response_bytes_ += chunk_len;
    if (end_stream) {
      response_complete_ = true;
    }

    if (chunk_len > 0) {
      auto chunk = std::make_unique<Buffer::OwnedImpl>();
      chunk->move(data);
      if (data_waiter_) {
        auto cb = std::move(data_waiter_);
        data_waiter_ = nullptr;
        cb(std::move(chunk));
      } else {
        data_queue_.push_back(std::move(chunk));
        addQueuedResponseBytes(chunk_len);
      }
    } else if (end_stream && data_waiter_) {
      auto cb = std::move(data_waiter_);
      data_waiter_ = nullptr;
      cb(nullptr);
    }
  }

  void onTrailers(Envoy::Http::ResponseTrailerMapPtr&& trailers) override {
    ASSERT(!reset_ && !completed_);
    response_complete_ = true;
    response_trailers_ = std::move(trailers);

    if (data_waiter_) {
      auto cb = std::move(data_waiter_);
      data_waiter_ = nullptr;
      cb(nullptr);
    }
    if (trailers_waiter_) {
      auto cb = std::move(trailers_waiter_);
      trailers_waiter_ = nullptr;
      cb(std::move(response_trailers_));
    }
  }

  void onComplete() override {
    ASSERT(!reset_ && !completed_);
    ASSERT(!headers_waiter_ && !data_waiter_ && !trailers_waiter_);
    ASSERT(stream_ != nullptr);
    if (!stream_->streamInfo().requestComplete().has_value()) {
      stream_->streamInfo().onRequestComplete();
    }
    completed_ = true;
    local_closed_ = true;
    response_complete_ = true;

    if (write_waiter_) {
      auto cb = std::move(write_waiter_);
      write_waiter_ = nullptr;
      cb(absl::FailedPreconditionError("stream is closed"));
    }
  }

  void onReset() override {
    if (completed_ || reset_) {
      return;
    }
    // `AsyncClientImpl::start()` invokes `onReset()` before returning `nullptr` on creation
    // failure, in which case `attachStream()` has not run and `stream_` is still `nullptr`.
    if (stream_ != nullptr && !stream_->streamInfo().requestComplete().has_value()) {
      stream_->streamInfo().onRequestComplete();
    }
    reset_ = true;
    local_closed_ = true;
    response_complete_ = true;

    response_headers_.reset();
    clearQueuedResponseData(/*notify_watermark=*/false);
    total_received_response_bytes_ = 0;
    response_trailers_.reset();

    if (write_waiter_) {
      auto cb = std::move(write_waiter_);
      write_waiter_ = nullptr;
      cb(absl::AbortedError("stream reset"));
    }
    if (headers_waiter_) {
      auto cb = std::move(headers_waiter_);
      headers_waiter_ = nullptr;
      cb(absl::AbortedError("stream reset"));
    }
    if (data_waiter_) {
      auto cb = std::move(data_waiter_);
      data_waiter_ = nullptr;
      cb(resetError());
    }
    if (trailers_waiter_) {
      auto cb = std::move(trailers_waiter_);
      trailers_waiter_ = nullptr;
      cb(resetError());
    }
  }

  // Envoy::Http::SidestreamWatermarkCallbacks
  void onSidestreamAboveHighWatermark() override { ++high_watermark_count_; }

  void onSidestreamBelowLowWatermark() override {
    ASSERT(high_watermark_count_ > 0);
    --high_watermark_count_;
    if (high_watermark_count_ == 0 && write_waiter_) {
      woken_by_watermark_ = true;
      auto cb = std::move(write_waiter_);
      write_waiter_ = nullptr;
      cb(absl::OkStatus());
    }
  }

  void
  addDownstreamWatermarkCallbacks(Envoy::Http::DownstreamWatermarkCallbacks& callbacks) override {
    ASSERT(downstream_watermark_callbacks_ == nullptr);
    downstream_watermark_callbacks_ = &callbacks;
    if (read_above_high_watermark_) {
      downstream_watermark_callbacks_->onAboveWriteBufferHighWatermark();
    }
  }

  void removeDownstreamWatermarkCallbacks(
      Envoy::Http::DownstreamWatermarkCallbacks& callbacks) override {
    ASSERT(downstream_watermark_callbacks_ == &callbacks);
    downstream_watermark_callbacks_ = nullptr;
  }

  Envoy::Http::AsyncClient::Stream* stream_{nullptr};
  Envoy::Http::RequestHeaderMapPtr request_headers_;
  Envoy::Http::RequestTrailerMapPtr request_trailers_;
  Envoy::Http::RequestMessagePtr request_message_;
  std::unique_ptr<StreamInfo::StreamInfoImpl> copied_stream_info_;

  const uint64_t read_buffer_high_watermark_;
  const uint64_t read_buffer_low_watermark_;
  uint64_t queued_response_bytes_{0};
  uint64_t total_received_response_bytes_{0};
  std::optional<uint64_t> max_response_body_size_;
  bool read_above_high_watermark_{false};
  bool response_body_over_limit_{false};
  Envoy::Http::DownstreamWatermarkCallbacks* downstream_watermark_callbacks_{nullptr};

  bool local_closed_{false};
  bool response_complete_{false};
  bool discarding_response_body_{false};
  bool completed_{false};
  bool reset_{false};
  bool woken_by_watermark_{false};
  uint32_t high_watermark_count_{0};
  uint32_t stream_info_handle_count_{0};

  Envoy::Http::ResponseHeaderMapPtr response_headers_;
  std::deque<Buffer::InstancePtr> data_queue_;
  Envoy::Http::ResponseTrailerMapPtr response_trailers_;

  absl::AnyInvocable<void(absl::Status)> write_waiter_;
  absl::AnyInvocable<void(absl::StatusOr<Envoy::Http::ResponseHeaderMapPtr>)> headers_waiter_;
  absl::AnyInvocable<void(absl::StatusOr<Buffer::InstancePtr>)> data_waiter_;
  absl::AnyInvocable<void(absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr>)> trailers_waiter_;
};

namespace {

class WriteReadyAwaitable : public LeafAwaitable<absl::Status> {
public:
  WriteReadyAwaitable(StreamStatePtr state, bool wait_for_watermark)
      : state_(std::move(state)), wait_for_watermark_(wait_for_watermark) {
    ASSERT(state_ != nullptr);
  }

protected:
  std::optional<absl::Status> tryImmediate() override {
    if (state_->reset_) {
      return absl::AbortedError("stream reset");
    }
    if (state_->local_closed_ || state_->response_complete_) {
      return absl::FailedPreconditionError("stream is closed");
    }
    if (!wait_for_watermark_ || state_->high_watermark_count_ == 0) {
      return absl::OkStatus();
    }
    return std::nullopt;
  }

  void onStart() override {
    ASSERT(!state_->write_waiter_);
    state_->write_waiter_ = [this](absl::Status status) { complete(std::move(status)); };
  }

  void onCancel() override { state_->write_waiter_ = nullptr; }

private:
  StreamStatePtr state_;
  const bool wait_for_watermark_;
};

Task<absl::Status> waitForWriteReady(StreamStatePtr state, bool wait_for_watermark) {
  for (;;) {
    CO_RETURN_IF_ERROR(co_await WriteReadyAwaitable(state, wait_for_watermark));
    if (!std::exchange(state->woken_by_watermark_, false)) {
      co_return absl::OkStatus();
    }
    // Defer resumption off the watermark callback stack so teardown paths that drain
    // watermarks before delivering onReset()/onComplete() update StreamState first.
    CO_RETURN_IF_ERROR(co_await yield());
  }
}

class HeadersAwaitable : public LeafAwaitable<absl::StatusOr<Envoy::Http::ResponseHeaderMapPtr>> {
public:
  explicit HeadersAwaitable(StreamStatePtr state) : state_(std::move(state)) {
    ASSERT(state_ != nullptr);
  }

protected:
  std::optional<absl::StatusOr<Envoy::Http::ResponseHeaderMapPtr>> tryImmediate() override {
    if (state_->reset_) {
      return absl::AbortedError("stream reset");
    }
    if (state_->response_headers_ != nullptr) {
      return std::move(state_->response_headers_);
    }
    ASSERT(!state_->completed_);
    return std::nullopt;
  }

  void onStart() override {
    ASSERT(!state_->headers_waiter_);
    state_->headers_waiter_ = [this](absl::StatusOr<Envoy::Http::ResponseHeaderMapPtr> res) {
      complete(std::move(res));
    };
  }

  void onCancel() override { state_->headers_waiter_ = nullptr; }

private:
  StreamStatePtr state_;
};

class DataAwaitable : public LeafAwaitable<absl::StatusOr<Buffer::InstancePtr>> {
public:
  explicit DataAwaitable(StreamStatePtr state) : state_(std::move(state)) {
    ASSERT(state_ != nullptr);
  }

protected:
  std::optional<absl::StatusOr<Buffer::InstancePtr>> tryImmediate() override {
    if (state_->reset_) {
      return state_->resetError();
    }
    if (!state_->data_queue_.empty()) {
      auto chunk = std::move(state_->data_queue_.front());
      state_->data_queue_.pop_front();
      state_->removeQueuedResponseBytes(chunk->length());
      return chunk;
    }
    if (state_->response_complete_ || state_->discarding_response_body_) {
      return Buffer::InstancePtr{nullptr};
    }
    return std::nullopt;
  }

  void onStart() override {
    ASSERT(!state_->data_waiter_);
    state_->data_waiter_ = [this](absl::StatusOr<Buffer::InstancePtr> res) {
      complete(std::move(res));
    };
  }

  void onCancel() override { state_->data_waiter_ = nullptr; }

private:
  StreamStatePtr state_;
};

class TrailersAwaitable : public LeafAwaitable<absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr>> {
public:
  explicit TrailersAwaitable(StreamStatePtr state) : state_(std::move(state)) {
    ASSERT(state_ != nullptr);
  }

protected:
  std::optional<absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr>> tryImmediate() override {
    if (state_->reset_) {
      return state_->resetError();
    }
    if (state_->response_complete_) {
      return std::move(state_->response_trailers_);
    }
    return std::nullopt;
  }

  void onStart() override {
    ASSERT(!state_->trailers_waiter_);
    state_->trailers_waiter_ = [this](absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr> res) {
      complete(std::move(res));
    };
  }

  void onCancel() override { state_->trailers_waiter_ = nullptr; }

private:
  StreamStatePtr state_;
};

Task<absl::StatusOr<Buffer::InstancePtr>> getDataImpl(StreamStatePtr state) {
  ASSERT(state != nullptr);
  co_return co_await DataAwaitable(std::move(state));
}

} // namespace

// ResponseDataReader

ResponseDataReader::ResponseDataReader(StreamStatePtr state) : state_(std::move(state)) {}

ResponseDataReader& ResponseDataReader::operator=(ResponseDataReader&& other) noexcept {
  if (this != &other) {
    if (state_ != nullptr) {
      state_->resetIfActive();
    }
    state_ = std::move(other.state_);
  }
  return *this;
}

ResponseDataReader::~ResponseDataReader() {
  if (state_ != nullptr) {
    state_->resetIfActive();
  }
}

Task<absl::StatusOr<Buffer::InstancePtr>> ResponseDataReader::getData() {
  return getDataImpl(state_);
}

Task<absl::StatusOr<Envoy::Http::ResponseTrailerMapPtr>>
ResponseDataReader::getTrailersImpl(ResponseDataReader reader) {
  // Move into a local so RAII reset runs before `final_suspend()` invokes a root task's `on_done`.
  auto local_reader = std::move(reader);
  ASSERT(local_reader.state_ != nullptr);
  local_reader.state_->discarding_response_body_ = true;
  if (local_reader.state_->data_waiter_) {
    auto cb = std::move(local_reader.state_->data_waiter_);
    local_reader.state_->data_waiter_ = nullptr;
    cb(nullptr);
  }
  local_reader.state_->clearQueuedResponseData(/*notify_watermark=*/true);

  ASSIGN_OR_CO_RETURN(auto trailers, co_await TrailersAwaitable(local_reader.state_));
  local_reader.state_.reset();
  co_return trailers;
}

// ResponseHeadersReader

ResponseHeadersReader::ResponseHeadersReader(StreamStatePtr state) : state_(std::move(state)) {}

ResponseHeadersReader& ResponseHeadersReader::operator=(ResponseHeadersReader&& other) noexcept {
  if (this != &other) {
    if (state_ != nullptr) {
      state_->resetIfActive();
    }
    state_ = std::move(other.state_);
  }
  return *this;
}

ResponseHeadersReader::~ResponseHeadersReader() {
  if (state_ != nullptr) {
    state_->resetIfActive();
  }
}

Task<absl::StatusOr<ResponseHeadersReader::ResponseHeaders>>
ResponseHeadersReader::getHeadersImpl(ResponseHeadersReader reader) {
  // Move into a local so RAII reset runs before `final_suspend()` invokes a root task's `on_done`.
  auto local_reader = std::move(reader);
  ASSERT(local_reader.state_ != nullptr);
  ASSIGN_OR_CO_RETURN(auto headers, co_await HeadersAwaitable(local_reader.state_));
  auto state = std::move(local_reader.state_);
  co_return ResponseHeaders{std::move(headers), ResponseDataReader(std::move(state))};
}

Task<absl::StatusOr<Envoy::Http::ResponseMessagePtr>>
ResponseHeadersReader::getFullResponseImpl(ResponseHeadersReader reader, uint64_t max_body_size) {
  // Move into a local so RAII reset runs before `final_suspend()` invokes a root task's `on_done`.
  auto local_reader = std::move(reader);
  ASSERT(local_reader.state_ != nullptr);
  local_reader.state_->max_response_body_size_ = max_body_size;
  if (local_reader.state_->total_received_response_bytes_ > max_body_size) {
    local_reader.state_->response_body_over_limit_ = true;
    local_reader.state_->clearQueuedResponseData(/*notify_watermark=*/false);
    // Destroying `local_reader` on return resets the stream if it is still active.
    co_return absl::ResourceExhaustedError("response body exceeded maximum size");
  }

  ASSIGN_OR_CO_RETURN(auto headers_res, co_await std::move(local_reader).getHeaders());
  auto response =
      std::make_unique<Envoy::Http::ResponseMessageImpl>(std::move(headers_res.headers));

  while (true) {
    ASSIGN_OR_CO_RETURN(auto chunk, co_await headers_res.reader.getData());
    if (chunk == nullptr) {
      break;
    }
    ASSERT(chunk->length() <= max_body_size &&
           response->body().length() <= max_body_size - chunk->length());
    response->body().move(*chunk);
  }

  ASSIGN_OR_CO_RETURN(auto trailers, co_await std::move(headers_res.reader).getTrailers());
  if (trailers != nullptr) {
    response->trailers(std::move(trailers));
  }
  co_return response;
}

// RequestDataSender

RequestDataSender::RequestDataSender(StreamStatePtr state) : state_(std::move(state)) {}

RequestDataSender& RequestDataSender::operator=(RequestDataSender&& other) noexcept {
  if (this != &other) {
    if (state_ != nullptr) {
      state_->resetIfActive();
    }
    state_ = std::move(other.state_);
  }
  return *this;
}

RequestDataSender::~RequestDataSender() {
  if (state_ != nullptr) {
    state_->resetIfActive();
  }
}

Task<absl::Status> RequestDataSender::sendDataImpl(StreamStatePtr state, Buffer::InstancePtr data) {
  ASSERT(state != nullptr);
  if (data == nullptr) {
    co_return co_await WriteReadyAwaitable(state, /*wait_for_watermark=*/false);
  }
  CO_RETURN_IF_ERROR(co_await waitForWriteReady(state, /*wait_for_watermark=*/true));
  ASSERT(!state->reset_ && !state->local_closed_ && !state->response_complete_);

  state->stream_->sendData(*data, /*end_stream=*/false);
  if (state->reset_) {
    co_return absl::AbortedError("stream reset");
  }
  co_return absl::OkStatus();
}

Task<absl::Status> RequestDataSender::sendFinalDataImpl(RequestDataSender sender,
                                                        Buffer::InstancePtr data) {
  // Move into a local so RAII reset runs before `final_suspend()` invokes a root task's `on_done`.
  auto local_sender = std::move(sender);
  ASSERT(local_sender.state_ != nullptr);
  const bool wait_for_watermark = data != nullptr && data->length() > 0;
  CO_RETURN_IF_ERROR(co_await waitForWriteReady(local_sender.state_, wait_for_watermark));

  auto state = std::move(local_sender.state_);
  ASSERT(!state->reset_ && !state->local_closed_ && !state->response_complete_);

  state->local_closed_ = true;
  if (data != nullptr) {
    state->stream_->sendData(*data, /*end_stream=*/true);
  } else {
    Buffer::OwnedImpl empty;
    state->stream_->sendData(empty, /*end_stream=*/true);
  }
  if (state->reset_) {
    co_return absl::AbortedError("stream reset");
  }
  co_return absl::OkStatus();
}

absl::Status RequestDataSender::sendTrailers(Envoy::Http::RequestTrailerMapPtr trailers) && {
  auto state = std::move(state_);
  ASSERT(state != nullptr);
  if (state->reset_) {
    return absl::AbortedError("stream reset");
  }
  if (state->local_closed_ || state->response_complete_) {
    return absl::FailedPreconditionError("stream is closed");
  }

  state->local_closed_ = true;
  if (trailers != nullptr) {
    state->request_trailers_ = std::move(trailers);
    state->stream_->sendTrailers(*state->request_trailers_);
  } else {
    Buffer::OwnedImpl empty;
    state->stream_->sendData(empty, /*end_stream=*/true);
  }
  if (state->reset_) {
    return absl::AbortedError("stream reset");
  }
  return absl::OkStatus();
}

// RequestHeadersSender

RequestHeadersSender::RequestHeadersSender(StreamStatePtr state) : state_(std::move(state)) {}

RequestHeadersSender& RequestHeadersSender::operator=(RequestHeadersSender&& other) noexcept {
  if (this != &other) {
    if (state_ != nullptr) {
      state_->resetIfActive();
    }
    state_ = std::move(other.state_);
  }
  return *this;
}

RequestHeadersSender::~RequestHeadersSender() {
  if (state_ != nullptr) {
    state_->resetIfActive();
  }
}

absl::StatusOr<RequestDataSender>
RequestHeadersSender::sendHeaders(Envoy::Http::RequestHeaderMapPtr headers) && {
  auto state = std::move(state_);
  ASSERT(state != nullptr);
  if (headers == nullptr) {
    state->resetIfActive();
    return absl::InvalidArgumentError("request headers must not be null");
  }
  if (state->reset_) {
    return absl::AbortedError("stream reset");
  }
  ASSERT(!state->local_closed_ && !state->response_complete_);

  state->request_headers_ = std::move(headers);
  state->stream_->streamInfo().setRequestHeaders(*state->request_headers_);
  state->stream_->sendHeaders(*state->request_headers_, /*end_stream=*/false);
  if (state->reset_) {
    return absl::AbortedError("stream reset");
  }
  return RequestDataSender(std::move(state));
}

absl::Status RequestHeadersSender::sendFinalHeaders(Envoy::Http::RequestHeaderMapPtr headers) && {
  auto state = std::move(state_);
  ASSERT(state != nullptr);
  if (headers == nullptr) {
    state->resetIfActive();
    return absl::InvalidArgumentError("request headers must not be null");
  }
  if (state->reset_) {
    return absl::AbortedError("stream reset");
  }
  ASSERT(!state->local_closed_ && !state->response_complete_);

  state->request_headers_ = std::move(headers);
  state->stream_->streamInfo().setRequestHeaders(*state->request_headers_);
  state->local_closed_ = true;
  state->stream_->sendHeaders(*state->request_headers_, /*end_stream=*/true);
  if (state->reset_) {
    return absl::AbortedError("stream reset");
  }
  return absl::OkStatus();
}

// StreamInfoHandle

StreamInfoHandle::StreamInfoHandle(StreamStatePtr state) : state_(std::move(state)) {
  ASSERT(state_ != nullptr);
  ++state_->stream_info_handle_count_;
}

StreamInfoHandle::StreamInfoHandle(const StreamInfoHandle& other) : state_(other.state_) {
  if (state_ != nullptr) {
    ++state_->stream_info_handle_count_;
  }
}

StreamInfoHandle& StreamInfoHandle::operator=(const StreamInfoHandle& other) {
  if (this != &other) {
    if (state_ != nullptr) {
      --state_->stream_info_handle_count_;
    }
    state_ = other.state_;
    if (state_ != nullptr) {
      ++state_->stream_info_handle_count_;
    }
  }
  return *this;
}

StreamInfoHandle::StreamInfoHandle(StreamInfoHandle&& other) noexcept
    : state_(std::move(other.state_)) {}

StreamInfoHandle& StreamInfoHandle::operator=(StreamInfoHandle&& other) noexcept {
  if (this != &other) {
    if (state_ != nullptr) {
      --state_->stream_info_handle_count_;
    }
    state_ = std::move(other.state_);
  }
  return *this;
}

StreamInfoHandle::~StreamInfoHandle() {
  if (state_ != nullptr) {
    --state_->stream_info_handle_count_;
  }
}

const StreamInfo::StreamInfo& StreamInfoHandle::streamInfo() const {
  ASSERT(state_ != nullptr);
  return state_->streamInfo();
}

// Free functions

absl::StatusOr<Stream> start(Envoy::Http::AsyncClient& async_client,
                             const Envoy::Http::AsyncClient::StreamOptions& options) {
  return StreamState::start(async_client, options);
}

Task<absl::StatusOr<Envoy::Http::ResponseMessagePtr>>
request(Envoy::Http::AsyncClient& async_client, Envoy::Http::RequestMessagePtr request,
        Envoy::Http::AsyncClient::StreamOptions options, uint64_t max_response_body_size) {
  if (request == nullptr) {
    co_return absl::InvalidArgumentError("request must not be null");
  }
  std::optional<ResponseHeadersReader> reader;
  {
    ASSIGN_OR_CO_RETURN(auto stream, start(async_client, options));
    CO_RETURN_IF_ERROR(
        StreamState::sendRequestMessage(std::move(stream.sender), std::move(request)));
    reader.emplace(std::move(stream.reader));
    // `stream.stream_info` goes out of scope here so stream destruction skips copying StreamInfo.
  }
  co_return co_await std::move(*reader).getFullResponse(max_response_body_size);
}

} // namespace Http
} // namespace Coroutine
} // namespace Envoy
