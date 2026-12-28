#include "upstream_connection_drainer.h"

#include <cstdint>
#include <memory>
#include <utility>

#include "envoy/event/dispatcher.h"
#include "envoy/network/connection.h"

#include "source/common/buffer/buffer_impl.h"

namespace Envoy {
namespace Extensions {
namespace Upstreams {
namespace Http {
namespace Tcp {
namespace Golang {

void UpstreamConnectionDrainer::drain(
    Envoy::Tcp::ConnectionPool::ConnectionDataPtr&& connection_data) {
  std::make_unique<UpstreamConnectionDrainer>(std::move(connection_data)).release()->start();
}

void UpstreamConnectionDrainer::onUpstreamData(Buffer::Instance& data, bool) {
  data.drain(data.length());
}

void UpstreamConnectionDrainer::onEvent(Network::ConnectionEvent event) {
  if (event != Network::ConnectionEvent::LocalClose &&
      event != Network::ConnectionEvent::RemoteClose) {
    return;
  }
  drain_timer_->disableTimer();
  connection().dispatcher().deferredDelete(std::unique_ptr<Event::DeferredDeletable>(this));
}

void UpstreamConnectionDrainer::start() {
  connection_data_->addUpstreamCallbacks(*this);
  // A reset rather than a FIN tells the upstream that the request it has is not whole.
  drain_timer_ = connection().dispatcher().createTimer([this]() {
    ENVOY_CONN_LOG(debug,
                   "golang http-tcp bridge resets an upstream connection whose queued data "
                   "was not written in time",
                   connection());
    connection().close(Network::ConnectionCloseType::AbortReset, "golang_bridge_drain_timeout");
  });
  drain_timer_->enableTimer(DrainTimeout);
  // Each write the socket takes restarts the bound. The callback outlives the drainer only on a
  // closed connection, which writes nothing more, and then it unregisters.
  connection().addBytesSentCallback(
      [drain_timer = std::weak_ptr<Event::Timer>(drain_timer_)](uint64_t) {
        const std::shared_ptr<Event::Timer> timer = drain_timer.lock();
        if (timer == nullptr) {
          return false;
        }
        timer->enableTimer(DrainTimeout);
        return true;
      });
  // The close may report itself before returning, so nothing touches the drainer after it.
  connection().close(Network::ConnectionCloseType::FlushWrite, "golang_bridge_drained");
}

} // namespace Golang
} // namespace Tcp
} // namespace Http
} // namespace Upstreams
} // namespace Extensions
} // namespace Envoy
