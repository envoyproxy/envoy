#include "test/common/tls/cert_selector/async_cert_selector.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {

Ssl::SelectionResult
AsyncTlsCertificateSelector::selectTlsContext(const SSL_CLIENT_HELLO&,
                                              Ssl::CertificateSelectionCallbackPtr cb) {
  ENVOY_LOG_MISC(info, "debug: select context");

  if (mode_ == "sync") {
    stats_.cert_selection_sync_.inc();
    auto& tls_context = selector_ctx_.getTlsContexts()[0];
    return {Ssl::SelectionResult::SelectionStatus::Success, {{&tls_context, false}}};
  }

  if (mode_ == "all" || mode_ == "all_staple") {
    // Lets the TLS library select from all the certificates, in configuration order, stapling their
    // OCSP responses with "all_staple".
    stats_.cert_selection_sync_.inc();
    Ssl::SelectionResult result{Ssl::SelectionResult::SelectionStatus::Success};
    for (const Ssl::TlsContext& tls_context : selector_ctx_.getTlsContexts()) {
      result.certificates.push_back({&tls_context, mode_ == "all_staple"});
    }
    return result;
  }

  if (mode_ == "all_but_first") {
    // Lets the TLS library select from all the certificates but the first, from whose SSL_CTX the
    // connection is created.
    stats_.cert_selection_sync_.inc();
    Ssl::SelectionResult result{Ssl::SelectionResult::SelectionStatus::Success};
    for (size_t i = 1; i < selector_ctx_.getTlsContexts().size(); ++i) {
      result.certificates.push_back({&selector_ctx_.getTlsContexts()[i], false});
    }
    return result;
  }

  if (mode_ == "async" || mode_ == "async_all") {
    // Selects the first certificate asynchronously, or with "async_all", all of them.
    ENVOY_LOG_MISC(info, "debug: select cert async");
    stats_.cert_selection_async_.inc();
    cb_ = std::move(cb);
    cb_->dispatcher().post([this] {
      selectTlsContextAsync();
      stats_.cert_selection_async_finished_.inc();
    });
    return {Ssl::SelectionResult::SelectionStatus::Pending};
  }

  if (mode_ == "sleep") {
    ENVOY_LOG_MISC(info, "debug: select cert sleep");
    // select cert async after 20ms
    stats_.cert_selection_sleep_.inc();
    cb_ = std::move(cb);
    selection_timer_ = cb_->dispatcher().createTimer([this] {
      selectTlsContextAsync();
      stats_.cert_selection_sleep_finished_.inc();
    });
    selection_timer_->enableTimer(std::chrono::milliseconds(20));
    return {Ssl::SelectionResult::SelectionStatus::Pending};
  }

  if (mode_ == "cancel") {
    // Expects the calling code to cancel the lookup before the 10 second timer fires.
    ENVOY_LOG_MISC(info, "debug: select cert cancel");
    stats_.cert_selection_cancel_.inc();
    auto timer = cb->dispatcher().createTimer(
        [] { IS_ENVOY_BUG("timer fired when it was expected to be canceled"); });
    timer->enableTimer(std::chrono::seconds(10));
    return {Ssl::SelectionResult::SelectionStatus::Pending,
            {},
            std::make_shared<CancellableSelectionHandle>(stats_.cert_selection_cancelled_,
                                                         std::move(cb), std::move(timer))};
  }

  stats_.cert_selection_failed_.inc();
  return {Ssl::SelectionResult::SelectionStatus::Failed};
};

void AsyncTlsCertificateSelector::selectTlsContextAsync() {
  ENVOY_LOG_MISC(info, "debug: select cert async done");
  Ssl::SelectedCertificates certificates;
  for (const Ssl::TlsContext& tls_context : selector_ctx_.getTlsContexts()) {
    certificates.push_back({&tls_context, false});
    if (mode_ != "async_all") {
      // choose the first one.
      break;
    }
  }
  cb_->onCertificateSelectionResult(certificates);
  selection_timer_.reset();
}

REGISTER_FACTORY(AsyncTlsCertificateSelectorFactory, Ssl::TlsCertificateSelectorConfigFactory);

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
