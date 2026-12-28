#pragma once

#include <memory>

#include "envoy/common/time.h"
#include "envoy/grpc/status.h"
#include "envoy/service/ext_proc/v3/external_processor.pb.h"

#include "gtest/gtest.h"

namespace Envoy {

class FakeStream;

namespace Upstream {
class ClusterManager;
} // namespace Upstream

namespace Extensions {
namespace HttpFilters {
namespace ExternalProcessing {

// Observes the real gRPC client's ext_proc callbacks and stream deletion. Actions on FakeStream
// wait for Envoy to finish handling the response without advancing simulated time: a successful
// write to FakeStream alone does not guarantee that Envoy has applied the response yet.
//
// install() decorates the server's gRPC client manager, leaving the production filter factory and
// its configuration validation in use. The time source must be the test's simulated clock.
// Each ext_proc stream carries an extra x-ext-proc-test-stream-id request metadata header to
// correlate callbacks with FakeStream. Tests inspecting initial metadata must account for this
// difference from production traffic. IDs are unique for the lifetime of this observer.
class ExtProcCallbackObserver {
public:
  explicit ExtProcCallbackObserver(TimeSource& time_source);
  ~ExtProcCallbackObserver();

  // Call from the integration server's ready callback, on its main thread before workers start.
  // The server owns the decorator and the original manager it delegates to.
  void install(Upstream::ClusterManager& manager);

  // These actions require the client stream's processing callbacks to remain attached. After
  // client half-close or reset, use FakeStream directly to inject late or unsolicited responses;
  // those responses cannot complete an observed processing callback.
  testing::AssertionResult
  sendResponse(FakeStream& stream,
               const envoy::service::ext_proc::v3::ProcessingResponse& response);
  testing::AssertionResult startStream(FakeStream& stream, bool send_headers = true);
  // Send trailers and wait for the underlying client stream to be deleted. This also works after
  // Envoy has half-closed and detached its processing callbacks for graceful shutdown. If the
  // client stream was already deleted, succeed immediately without sending trailers again.
  testing::AssertionResult finishStream(FakeStream& stream, Grpc::Status::GrpcStatus status);

private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace ExternalProcessing
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
