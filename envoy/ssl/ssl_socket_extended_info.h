#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "envoy/common/pure.h"
#include "envoy/event/dispatcher.h"
#include "envoy/ssl/handshaker.h"

#include "absl/strings/string_view.h"
#include "openssl/ssl.h"
#include "openssl/x509.h"

namespace Envoy {
namespace Ssl {

// Opaque type defined and used by the ``ServerContext``.
struct TlsContext;

enum class ClientValidationStatus { NotValidated, NoClientCertificate, Validated, Failed };

enum class ValidateStatus {
  NotStarted,
  Pending,
  Successful,
  Failed,
};

enum class CertificateSelectionStatus {
  NotStarted,
  Pending,
  Successful,
  Failed,
};

/**
 * Used to return the result from an asynchronous cert validation.
 */
class ValidateResultCallback {
public:
  virtual ~ValidateResultCallback() = default;

  virtual Event::Dispatcher& dispatcher() PURE;

  /**
   * Called when the asynchronous cert validation completes.
   * @param succeeded true if the validation succeeds
   * @param detailed_status detailed status of the underlying validation. Depending on the
   *        validation configuration, `succeeded` may be true but `detailed_status` might
   *        indicate a failure. This detailed status can be used to inform routing
   *        decisions.
   * @param error_details failure details, only used if the validation fails.
   * @param tls_alert the TLS error related to the failure, only used if the validation fails.
   */
  virtual void onCertValidationResult(bool succeeded, ClientValidationStatus detailed_status,
                                      const std::string& error_details, uint8_t tls_alert) PURE;
};

using ValidateResultCallbackPtr = std::unique_ptr<ValidateResultCallback>;

class SslExtendedSocketInfo {
public:
  virtual ~SslExtendedSocketInfo() = default;

  /**
   * Set the peer certificate validation status.
   **/
  virtual void setCertificateValidationStatus(ClientValidationStatus validated) PURE;

  /**
   * @return ClientValidationStatus The peer certificate validation status.
   **/
  virtual ClientValidationStatus certificateValidationStatus() const PURE;

  /**
   * @return ValidateResultCallbackPtr a callback used to return the validation result.
   */
  virtual ValidateResultCallbackPtr createValidateResultCallback() PURE;

  /**
   * Called after the cert validation completes either synchronously or asynchronously.
   * @param succeeded true if the validation succeeded.
   * @param async true if the validation is completed asynchronously.
   */
  virtual void onCertificateValidationCompleted(bool succeeded, bool async) PURE;

  /**
   * @return ValidateStatus the validation status.
   */
  virtual ValidateStatus certificateValidationResult() const PURE;

  /**
   * Called when doing asynchronous cert validation.
   * @return uint8_t represents the TLS alert populated by cert validator in
   * case of failure.
   */
  virtual uint8_t certificateValidationAlert() const PURE;

  /**
   * @return CertificateSelectionCallbackPtr a callback used to return the cert selection result.
   */
  virtual CertificateSelectionCallbackPtr createCertificateSelectionCallback() PURE;

  /**
   * Attach additional certificate selection data to the TLS socket connection.
   */
  virtual void
  setCertSelectionHandle(Ssl::SelectionHandleConstSharedPtr cert_selection_handle) PURE;

  /**
   * Called after the cert selection completes either synchronously or asynchronously.
   * @param certificates the selected certificates, in decreasing order of preference. It's empty
   * when selection failed.
   * @param async true if the selection is completed asynchronously.
   */
  virtual void onCertificateSelectionCompleted(const std::vector<SelectedCertificate>& certificates,
                                               bool async) PURE;

  /**
   * Called on each step of the server handshake after the TLS library has selected a certificate
   * from the credentials of the selected certificates.
   * @param selected_ctx the TLS context of the certificate that the TLS library selected.
   */
  virtual void onCredentialSelected(const TlsContext& selected_ctx) PURE;

  /**
   * @return CertificateSelectionStatus the cert selection status.
   */
  virtual CertificateSelectionStatus certificateSelectionResult() const PURE;

  /**
   * Set detailed certificate validation error information.
   * @param error_details the detailed error message from certificate validation.
   */
  virtual void setCertificateValidationError(absl::string_view error_details) PURE;

  /**
   * @return the detailed certificate validation error message, or empty if none.
   */
  virtual absl::string_view certificateValidationError() const PURE;

  /**
   * Store the validated certificate chain built by the cert validator.
   * @param chain the validated chain where chain[0] = leaf, chain[1] = direct issuer, etc.
   */
  virtual void setValidatedCertChain(std::vector<bssl::UniquePtr<X509>> chain) PURE;

  /**
   * Store the signature algorithm the local end signed the handshake with.
   * @param sigalg the TLS SignatureScheme code point, or 0 if the local end did not sign.
   */
  virtual void setLocalSignatureAlgorithm(uint16_t sigalg) PURE;

  /**
   * @return the signature algorithm stored by setLocalSignatureAlgorithm(), or 0 if none.
   */
  virtual uint16_t localSignatureAlgorithm() const PURE;
};

} // namespace Ssl
} // namespace Envoy
