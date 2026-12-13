#pragma once

#include <chrono>

#include "envoy/common/conn_pool.h"
#include "envoy/event/timer.h"

#include "source/common/common/linked_object.h"

namespace Envoy {
namespace ConnectionPool {

class ConnPoolImplBase;
struct AttachContext;

// PendingStream is the base class tracking streams for which a connection has been created but not
// yet established.
class PendingStream : public LinkedObject<PendingStream>, public ConnectionPool::Cancellable {
public:
  PendingStream(ConnPoolImplBase& parent, bool can_send_early_data);
  ~PendingStream() override;

  // ConnectionPool::Cancellable
  void cancel(Envoy::ConnectionPool::CancelPolicy policy) override;

  // The context here returns a pointer to whatever context is provided with newStream(),
  // which will be passed back to the parent in onPoolReady or onPoolFailure.
  virtual AttachContext& context() PURE;

  ConnPoolImplBase& parent_;
  // The request can be sent as early data.
  bool can_send_early_data_;
  // Fires once the stream has waited the cluster's pending request timeout. Set only when the
  // cluster configures one. Owned here so that the stream leaving the queue disarms it.
  Event::TimerPtr timeout_timer_;
  // True once the timeout passed while the pool was still establishing a connection to the host.
  // The stream is then failed once a connection connects without serving it. The pool counts such
  // streams.
  bool deadline_passed_{false};
};

using PendingStreamPtr = std::unique_ptr<PendingStream>;

} // namespace ConnectionPool
} // namespace Envoy
