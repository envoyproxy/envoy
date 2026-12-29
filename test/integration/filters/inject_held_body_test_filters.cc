#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "envoy/event/timer.h"
#include "envoy/http/filter.h"
#include "envoy/registry/registry.h"
#include "envoy/server/filter_config.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/extensions/filters/http/common/pass_through_filter.h"

#include "test/extensions/filters/http/common/empty_http_filter_config.h"
#include "test/integration/filters/test_filters.pb.h"

namespace Envoy {

// Shared by the two filters below in one direction of one stream, so that they act in an order
// that does not depend on timing.
struct HeldBodyState {
  // Continues the headers stopped by ContinueHeadersOnSignalFilter.
  std::function<void()> continue_headers_;
};
using HeldBodyStateSharedPtr = std::shared_ptr<HeldBodyState>;

// Sends the headers on and holds the body itself, as a filter that streams the body to another
// service does (e.g. ext_proc in STREAMED body mode). Once the stream has ended, and from outside
// of the filter callback, it first signals ContinueHeadersOnSignalFilter to continue the headers
// and then injects the body it holds as the end of the stream. Trailers are not supported.
class InjectHeldBodyFilter : public Http::PassThroughFilter {
public:
  explicit InjectHeldBodyFilter(HeldBodyStateSharedPtr state) : state_(std::move(state)) {}

  void onDestroy() override {
    destroyed_ = true;
    // The timer is not destroyed from inside its own callback: it goes away with the filter.
    if (!in_timer_callback_) {
      timer_.reset();
    }
  }

  Http::FilterDataStatus decodeData(Buffer::Instance& data, bool end_stream) override {
    body_.move(data);
    if (end_stream) {
      timer_ = decoder_callbacks_->dispatcher().createTimer([this]() {
        // Continuing the headers may end up destroying the stream.
        if (signalLaterFilter()) {
          decoder_callbacks_->injectDecodedDataToFilterChain(body_, true);
        }
      });
      timer_->enableTimer(std::chrono::milliseconds(0));
    }
    return Http::FilterDataStatus::StopIterationNoBuffer;
  }

  Http::FilterDataStatus encodeData(Buffer::Instance& data, bool end_stream) override {
    body_.move(data);
    if (end_stream) {
      timer_ = encoder_callbacks_->dispatcher().createTimer([this]() {
        // Continuing the headers may end up destroying the stream.
        if (signalLaterFilter()) {
          encoder_callbacks_->injectEncodedDataToFilterChain(body_, true);
        }
      });
      timer_->enableTimer(std::chrono::milliseconds(0));
    }
    return Http::FilterDataStatus::StopIterationNoBuffer;
  }

private:
  // Returns whether the stream is still there afterwards.
  bool signalLaterFilter() {
    in_timer_callback_ = true;
    if (state_->continue_headers_ != nullptr) {
      state_->continue_headers_();
    }
    in_timer_callback_ = false;
    return !destroyed_;
  }

  const HeldBodyStateSharedPtr state_;
  Buffer::OwnedImpl body_;
  Event::TimerPtr timer_;
  bool in_timer_callback_{};
  bool destroyed_{};
};

// Stops the headers, unless they end the stream, until InjectHeldBodyFilter signals it to continue
// them, as a filter that makes a call out on the headers does (e.g. ext_authz).
class ContinueHeadersOnSignalFilter : public Http::PassThroughFilter {
public:
  explicit ContinueHeadersOnSignalFilter(HeldBodyStateSharedPtr state) : state_(std::move(state)) {}

  void onDestroy() override { state_->continue_headers_ = nullptr; }

  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap&, bool end_stream) override {
    if (end_stream) {
      return Http::FilterHeadersStatus::Continue;
    }
    state_->continue_headers_ = [this]() { decoder_callbacks_->continueDecoding(); };
    return Http::FilterHeadersStatus::StopIteration;
  }

  Http::FilterHeadersStatus encodeHeaders(Http::ResponseHeaderMap&, bool end_stream) override {
    if (end_stream) {
      return Http::FilterHeadersStatus::Continue;
    }
    state_->continue_headers_ = [this]() { encoder_callbacks_->continueEncoding(); };
    return Http::FilterHeadersStatus::StopIteration;
  }

private:
  const HeldBodyStateSharedPtr state_;
};

// Adds InjectHeldBodyFilter followed by ContinueHeadersOnSignalFilter, in the order of iteration,
// to each direction of the stream. Each filter instance only takes part in one direction.
class InjectHeldBodyFiltersFactory
    : public Extensions::HttpFilters::Common::UniqueEmptyHttpDualFilterConfig<
          test::integration::filters::InjectHeldBodyFiltersConfig> {
public:
  InjectHeldBodyFiltersFactory()
      : Extensions::HttpFilters::Common::UniqueEmptyHttpDualFilterConfig<
            test::integration::filters::InjectHeldBodyFiltersConfig>("inject-held-body-filters") {}

  absl::StatusOr<Http::FilterFactoryCb>
  createDualFilter(const std::string&, Server::Configuration::ServerFactoryContext&) override {
    return [](Http::FilterChainFactoryCallbacks& callbacks) -> void {
      auto request_state = std::make_shared<HeldBodyState>();
      callbacks.addStreamDecoderFilter(std::make_shared<InjectHeldBodyFilter>(request_state));
      callbacks.addStreamDecoderFilter(
          std::make_shared<ContinueHeadersOnSignalFilter>(request_state));
      // Encoder filters are iterated in the reverse order.
      auto response_state = std::make_shared<HeldBodyState>();
      callbacks.addStreamEncoderFilter(
          std::make_shared<ContinueHeadersOnSignalFilter>(response_state));
      callbacks.addStreamEncoderFilter(std::make_shared<InjectHeldBodyFilter>(response_state));
    };
  }
};

static Registry::RegisterFactory<InjectHeldBodyFiltersFactory,
                                 Server::Configuration::NamedHttpFilterConfigFactory>
    register_;
static Registry::RegisterFactory<InjectHeldBodyFiltersFactory,
                                 Server::Configuration::UpstreamHttpFilterConfigFactory>
    register_upstream_;

} // namespace Envoy
