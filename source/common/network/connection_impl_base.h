#pragma once

#include <optional>
#include <string>
#include <vector>

#include "envoy/event/dispatcher.h"

#include "source/common/common/logger.h"
#include "source/common/network/filter_manager_impl.h"

namespace Envoy {
namespace Network {

class ConnectionImplBase : public FilterManagerConnection,
                           protected Logger::Loggable<Logger::Id::connection> {
public:
  /**
   * Add a connection id to a hash key
   * @param hash_key the current hash key -- the function will only append to this vector
   * @param connection_id the 64-bit connection id
   */
  static void addIdToHashKey(std::vector<uint8_t>& hash_key, uint64_t connection_id);

  ConnectionImplBase(Event::Dispatcher& dispatcher, uint64_t id);

  // Network::Connection
  void addConnectionCallbacks(ConnectionCallbacks& cb) override;
  void removeConnectionCallbacks(ConnectionCallbacks& cb) override;
  void onDrain(ConnectionDrainEvent drain_event) override;

  // Network::FilterManagerConnection
  void onFilterAboveHighWatermark() override;
  void onFilterBelowLowWatermark() override;

  Event::Dispatcher& dispatcher() const override { return dispatcher_; }
  uint64_t id() const override { return id_; }
  void hashKey(std::vector<uint8_t>& hash) const override;
  void setConnectionStats(const ConnectionStats& stats) override;
  void setDelayedCloseTimeout(std::chrono::milliseconds timeout) override;
  absl::Span<const std::string> localCloseReasons() const override { return local_close_reasons_; }

  // ScopeTrackedObject
  OptRef<const StreamInfo::StreamInfo> trackedStream() const override;

protected:
  void initializeDelayedCloseTimer();

  bool inDelayedClose() const {
    return delayed_close_state_ != DelayedCloseState::None &&
           delayed_close_state_ != DelayedCloseState::ResetWaitingForFilters;
  }

  void raiseConnectionEvent(ConnectionEvent event);

  virtual void closeConnectionImmediately() PURE;

  void closeConnectionImmediatelyWithDetails(absl::string_view local_close_details) {
    setLocalCloseReason(local_close_details);
    closeConnectionImmediately();
  }

  absl::string_view localCloseReason() const override { return local_close_reason_; }
  virtual void setLocalCloseReason(absl::string_view local_close_reason) {
    local_close_reasons_.emplace_back(local_close_reason);
    local_close_reason_ = std::string(local_close_reason);
  }

  // Connection close transitions. A peer reset closes the socket as a remote reset.
  //   None + FlushWrite                  -> CloseAfterFlush or immediate close
  //   None + FlushWriteAndDelay          -> CloseAfterFlushAndWait with a timeout,
  //                                        CloseAfterFlush or immediate close without one
  //   Graceful wait + another flush close -> update the graceful wait to match the latest request
  //   Open or graceful wait + supported reset drain -> ResetWaitingForFilters until filters
  //                                                    release the close, if they hold it
  //   Unsupported reset drain -> preserve a pending graceful close or reset immediately
  //   ResetWaitingForFilters + local close released -> ResetAfterFlush or immediate reset
  //   ResetWaitingForFilters + remote close released -> close as a remote close
  //   ResetAfterFlush + empty write and TCP send queues -> reset
  //   Either reset state + deadline -> reset
  //   Either reset state + Abort or NoFlush -> reset immediately
  //   Either reset state + another flush close or reset drain -> keep the original deadline
  // ResetWaitingForFilters reports State::Open so filters can inject pending writes. Reads are
  // discarded in both reset states. ResetAfterFlush reports State::Closing and disallows writes
  // from filters. QUIC uses only the graceful close states.
  enum class DelayedCloseState {
    None,
    // The socket will be closed immediately after the buffer is flushed _or_ if a period of
    // inactivity after the last write event greater than or equal to delayed_close_timeout_ has
    // elapsed.
    CloseAfterFlush,
    // The socket will be closed after a grace period of delayed_close_timeout_ has elapsed after
    // the socket is flushed _or_ if a period of inactivity after the last write event greater than
    // or equal to delayed_close_timeout_ has elapsed.
    CloseAfterFlushAndWait,
    ResetWaitingForFilters,
    ResetAfterFlush,
  };
  DelayedCloseState delayed_close_state_{DelayedCloseState::None};

  Event::TimerPtr delayed_close_timer_;
  std::chrono::milliseconds delayed_close_timeout_{0};
  // Should be set with setLocalCloseReason.
  std::string local_close_reason_;
  // Every reason passed to setLocalCloseReason, in order.
  std::vector<std::string> local_close_reasons_;
  Event::Dispatcher& dispatcher_;
  const uint64_t id_;
  std::list<ConnectionCallbacks*> callbacks_;
  // Set once the connection has been notified of a drain sequence via onDrain(). Retained so that
  // callbacks registered after the notification are replayed it (see addConnectionCallbacks()).
  std::optional<ConnectionDrainEvent> drain_event_;
  std::unique_ptr<ConnectionStats> connection_stats_;
  // Number of sources above their high watermark. ConnectionCallbacks are notified on
  // transitions (0→1, 1→0).
  uint32_t above_high_watermark_count_{0};

private:
  // Callback issued when a delayed close timeout triggers.
  void onDelayedCloseTimeout();
};

} // namespace Network
} // namespace Envoy
