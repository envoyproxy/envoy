#include "source/common/http/muxdemux.h"

#include <algorithm>
#include <memory>
#include <utility>

#include "envoy/buffer/buffer.h"
#include "envoy/http/async_client.h"
#include "envoy/http/header_map.h"
#include "envoy/server/factory_context.h"
#include "envoy/upstream/thread_local_cluster.h"

#include "source/common/common/assert.h"

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"

namespace Envoy {
namespace Http {

void MultiStream::multicastHeaders(RequestHeaderMap& headers, bool end_stream) {
  const std::weak_ptr<bool> alive = alive_;
  for (CallbacksFacade& facade : callbacks_facades_) {
    if (!facade.is_idle_) {
      facade.stream_->sendHeaders(headers, end_stream);
      if (alive.expired()) {
        // A stream callback released this MultiStream, which reset the remaining streams.
        return;
      }
    }
  }
}

void MultiStream::multicastData(Buffer::Instance& data, bool end_stream) {
  // Count the streams to send to before sending: a stream can complete synchronously in sendData()
  // and decrement active_streams_.
  const size_t streams_to_send =
      std::count_if(callbacks_facades_.begin(), callbacks_facades_.end(),
                    [](const CallbacksFacade& facade) { return !facade.is_idle_; });
  // Make a copy of data to workaround the sendData call moving slices out of the buffer.
  // We only need to do it, if there is more than 1 stream.
  Buffer::OwnedImpl copy;
  if (streams_to_send > 1) {
    copy.add(data);
  }
  const std::weak_ptr<bool> alive = alive_;
  size_t streams_done = 0;
  for (CallbacksFacade& facade : callbacks_facades_) {
    if (!facade.is_idle_) {
      facade.stream_->sendData(data, end_stream);
      if (alive.expired()) {
        // A stream callback released this MultiStream, which reset the remaining streams.
        return;
      }
      ++streams_done;
      if (data.length() == 0) {
        // Avoid copy on the last call to sendData
        if (streams_done + 1 < streams_to_send) {
          data.add(copy);
        } else {
          data.move(copy);
        }
      }
    }
  }
}

void MultiStream::multicastTrailers(RequestTrailerMap& trailers) {
  const std::weak_ptr<bool> alive = alive_;
  for (CallbacksFacade& facade : callbacks_facades_) {
    if (!facade.is_idle_) {
      facade.stream_->sendTrailers(trailers);
      if (alive.expired()) {
        // A stream callback released this MultiStream, which reset the remaining streams.
        return;
      }
    }
  }
}

void MultiStream::multicastReset() {
  const std::weak_ptr<bool> alive = alive_;
  for (CallbacksFacade& facade : callbacks_facades_) {
    if (!facade.is_idle_) {
      facade.stream_->reset();
      if (alive.expired()) {
        // A stream callback released this MultiStream, which reset the remaining streams.
        return;
      }
      facade.is_idle_ = true;
    }
  }
  if (auto muxdemux = muxdemux_.lock()) {
    muxdemux->switchToIdle();
  }
}

// TODO(yavlasov): This is a temporary solution to allow using weak_ptr in AsyncClient::start.
// It will be removed once AsyncClient::start accepts weak_ptr to callbacks.
void MultiStream::CallbacksFacade::onHeaders(ResponseHeaderMapPtr&& headers, bool end_stream) {
  if (auto callbacks = callbacks_.lock()) {
    callbacks->onHeaders(std::move(headers), end_stream);
  }
}

void MultiStream::CallbacksFacade::onData(Buffer::Instance& data, bool end_stream) {
  if (auto callbacks = callbacks_.lock()) {
    callbacks->onData(data, end_stream);
  }
}

void MultiStream::CallbacksFacade::onTrailers(ResponseTrailerMapPtr&& trailers) {
  if (auto callbacks = callbacks_.lock()) {
    callbacks->onTrailers(std::move(trailers));
  }
}

void MultiStream::CallbacksFacade::onComplete() {
  if (is_idle_) {
    return;
  }
  is_idle_ = true;
  // Update the MultiStream before calling the callbacks: they may release the MultiStream, which
  // destroys this facade.
  multistream_.maybeSwitchToIdle();
  if (auto callbacks = callbacks_.lock()) {
    callbacks->onComplete();
  }
}

void MultiStream::CallbacksFacade::onReset() {
  if (is_idle_) {
    return;
  }
  is_idle_ = true;
  // Update the MultiStream before calling the callbacks: they may release the MultiStream, which
  // destroys this facade.
  multistream_.maybeSwitchToIdle();
  if (auto callbacks = callbacks_.lock()) {
    callbacks->onReset();
  }
}

MultiStream::~MultiStream() { multicastReset(); }

absl::Status MultiStream::addStream(const AsyncClient::StreamOptions& options,
                                    absl::string_view cluster_name,
                                    std::weak_ptr<AsyncClient::StreamCallbacks> callbacks,
                                    Server::Configuration::ServerFactoryContext& factory_context) {
  Envoy::Upstream::ThreadLocalCluster* cluster =
      factory_context.clusterManager().getThreadLocalCluster(cluster_name);
  if (cluster == nullptr) {
    // Allow missing clusters in case control plane did not converge yet.
    // TODO(yanavlasov): We can possibly fail request here as well.
    return absl::OkStatus();
  }
  callbacks_facades_.emplace_back(*this, callbacks);
  AsyncClient::Stream* stream =
      cluster->httpAsyncClient().start(callbacks_facades_.back(), options);
  if (stream == nullptr) {
    callbacks_facades_.pop_back();
    return absl::InternalError(absl::StrCat("Failed to start stream for cluster ", cluster_name));
  }
  callbacks_facades_.back().stream_ = stream;
  // If at least one stream was successfully started, multiplexer is not idle anymore.
  ++active_streams_;
  return absl::OkStatus();
}

void MultiStream::maybeSwitchToIdle() {
  ASSERT(active_streams_ > 0);
  --active_streams_;
  if (active_streams_ > 0) {
    return;
  }
  if (auto muxdemux = muxdemux_.lock()) {
    muxdemux->switchToIdle();
  }
}

MuxDemux::MuxDemux(Server::Configuration::ServerFactoryContext& context)
    : factory_context_(context) {}

MuxDemux::~MuxDemux() = default;

absl::StatusOr<std::unique_ptr<MultiStream>>
MuxDemux::multicast(const AsyncClient::StreamOptions& options,
                    absl::Span<const Callbacks> callbacks) {
  // Sanity checks
  if (callbacks.empty()) {
    return absl::InvalidArgumentError("No callbacks provided");
  }
  if (std::any_of(callbacks.begin(), callbacks.end(),
                  [](const Callbacks& callback) { return callback.cluster_name.empty(); })) {
    return absl::InvalidArgumentError("Cluster name is empty");
  }
  if (std::any_of(callbacks.begin(), callbacks.end(),
                  [](const Callbacks& callback) { return callback.callbacks.use_count() == 0; })) {
    return absl::InvalidArgumentError("Callbacks are null");
  }

  auto multistream = std::unique_ptr<MultiStream>(new MultiStream(shared_from_this()));
  multistream->callbacks_facades_.reserve(callbacks.size());
  for (const Callbacks& callback : callbacks) {
    // Use per-backend options if provided, otherwise fall back to the default options.
    const AsyncClient::StreamOptions& effective_options =
        callback.options.has_value() ? callback.options.value() : options;
    absl::Status status = multistream->addStream(effective_options, callback.cluster_name,
                                                 callback.callbacks, factory_context_);
    if (!status.ok()) {
      return status;
    }
  }
  // If no streams were actually started, return error.
  if (multistream->isIdle()) {
    return absl::InternalError("No streams were started");
  }

  is_idle_ = false;
  return multistream;
}

} // namespace Http
} // namespace Envoy
