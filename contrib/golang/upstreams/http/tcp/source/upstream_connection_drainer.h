#pragma once

#include <chrono>
#include <memory>

#include "envoy/event/deferred_deletable.h"
#include "envoy/event/timer.h"
#include "envoy/tcp/conn_pool.h"

#include "source/common/common/logger.h"

namespace Envoy {
namespace Extensions {
namespace Upstreams {
namespace Http {
namespace Tcp {
namespace Golang {

// Holds an upstream connection the bridge closes while some data the plugin sent is still queued,
// since closing at once would cut the request short behind a FIN that makes it look whole. Holding
// the connection data keeps the pool from handing the connection to another request. The pool
// reports every close of the connection to the holder of its data, its own teardown included, so
// the drainer always reaches the close event that deletes it.
class UpstreamConnectionDrainer : public Envoy::Tcp::ConnectionPool::UpstreamCallbacks,
                                  public Event::DeferredDeletable,
                                  public Logger::Loggable<Logger::Id::golang> {
public:
  // How long a drained upstream connection may go without writing any of what the plugin sent
  // before Envoy resets it. It matches the HTTP connection manager's default delayed close timeout,
  // which also restarts on write progress.
  static constexpr std::chrono::milliseconds DrainTimeout{1000};

  explicit UpstreamConnectionDrainer(
      Envoy::Tcp::ConnectionPool::ConnectionDataPtr&& connection_data)
      : connection_data_(std::move(connection_data)) {}

  // Starts a drain. The drainer owns itself until its close event hands it to the dispatcher.
  static void drain(Envoy::Tcp::ConnectionPool::ConnectionDataPtr&& connection_data);

  // Registers for the connection's events, starts the bound and closes the connection once the
  // socket has written what is queued. The close may report itself before this returns, so nothing
  // touches the drainer after it.
  void start();

  // Tcp::ConnectionPool::UpstreamCallbacks
  // A connection closing with FlushWrite reads nothing more, so this only completes the interface.
  void onUpstreamData(Buffer::Instance& data, bool) override;
  void onEvent(Network::ConnectionEvent event) override;
  void onAboveWriteBufferHighWatermark() override {}
  void onBelowWriteBufferLowWatermark() override {}

private:
  Network::ClientConnection& connection() { return connection_data_->connection(); }

  Envoy::Tcp::ConnectionPool::ConnectionDataPtr connection_data_;
  std::shared_ptr<Event::Timer> drain_timer_;
};

} // namespace Golang
} // namespace Tcp
} // namespace Http
} // namespace Upstreams
} // namespace Extensions
} // namespace Envoy
