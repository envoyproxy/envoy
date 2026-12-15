#pragma once

#ifndef BSSL_COMPAT_SSL_CREDENTIAL_H
#define BSSL_COMPAT_SSL_CREDENTIAL_H

#include <openssl/ssl.h>
#include <ossl.h>

#include <atomic>
#include <cstdint>
#include <vector>

/*
 * OpenSSL has no SSL_CREDENTIAL API, so this is an implementation of BoringSSL's X.509
 * credentials on top of OpenSSL. A credential holds a certificate chain, its private key and
 * optionally an OCSP response. SSL_add1_credential() adds it to an SSL's list of credentials,
 * and bssl_compat_apply_credentials() then selects the first credential that the client can use,
 * by BoringSSL's rules, and applies it to the SSL with SSL_use_cert_and_key().
 *
 * Private key methods aren't supported, as with SSL_CTX_set_private_key_method().
 */
struct ssl_credential_st {
  std::atomic<int> references{1};
  bssl::UniquePtr<X509> leaf;
  bssl::UniquePtr<STACK_OF(X509)> intermediates;
  bssl::UniquePtr<EVP_PKEY> private_key;
  bool has_ocsp_response{false};
  std::vector<uint8_t> ocsp_response;
  // OpenSSL's ex_data, of its class for applications, which only credentials use.
  ossl_CRYPTO_EX_DATA ex_data{};
};

// The OpenSSL ex_data class of SSL_CREDENTIALs.
#define BSSL_COMPAT_CREDENTIAL_EX_INDEX ossl_CRYPTO_EX_INDEX_APP

/*
 * Adds a reference to `credential` to the credentials of `ssl`. Returns false if the credential
 * has no certificate or private key.
 */
bool bssl_compat_add_credential(SSL* ssl, SSL_CREDENTIAL* credential);

/*
 * Removes the credentials of `ssl`, and the selected one.
 */
void bssl_compat_clear_credentials(SSL* ssl);

/*
 * Saves the client's cipher suites from the ClientHello, for bssl_compat_apply_credentials(). This
 * must be called from the ClientHello callback, since OpenSSL consumes them afterwards. They are
 * only saved if credentials were added to `ssl`, or if `pending` is true: the certificate selection
 * is pending, so credentials may be added before the handshake resumes, and the ClientHello
 * callback isn't called again if the SSL_CTX that it was set on has been replaced.
 */
void bssl_compat_save_client_cipher_suites(SSL* ssl, const uint8_t* cipher_suites, size_t len,
                                           bool pending);

/*
 * Returns the credential that bssl_compat_apply_credentials() selected for `ssl`, or null.
 */
const SSL_CREDENTIAL* bssl_compat_selected_credential(const SSL* ssl);

/*
 * If credentials were added to `ssl`, selects the first that the client can use and applies it to
 * `ssl`. This must be called once the ClientHello's extensions have been parsed, and before
 * OpenSSL selects the cipher suite and signature algorithm. Returns false, with the alert to send
 * in `out_alert`, if the client can use none of them or applying one failed.
 */
bool bssl_compat_apply_credentials(SSL* ssl, int* out_alert);

#endif // BSSL_COMPAT_SSL_CREDENTIAL_H
