#pragma once

#include <memory>

#include "envoy/router/router.h"

#include "source/common/http/response_decoder_impl_base.h"

namespace Envoy {
namespace Router {

class UpstreamToDownstreamImplBase : public UpstreamToDownstream {
public:
  Http::ResponseDecoderHandlePtr createResponseDecoderHandle() override {
    // Allocated on the first handle request. A handle observes the liveness of this object only
    // through a weak reference, and no handle exists before the first call.
    if (live_trackable_ == nullptr) {
      live_trackable_ = std::make_shared<bool>(true);
    }
    return std::make_unique<Http::ResponseDecoderHandleImpl>(live_trackable_, *this);
  }

private:
  std::shared_ptr<bool> live_trackable_;
};

} // namespace Router
} // namespace Envoy
