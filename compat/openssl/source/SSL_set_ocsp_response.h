#pragma once

#ifndef BSSL_COMPAT_SSL_SET_OCSP_RESPONSE_H
#define BSSL_COMPAT_SSL_SET_OCSP_RESPONSE_H

#include <openssl/ssl.h>

/*
 * Stores `response` to be stapled for `ssl` if the client requested OCSP stapling, from the
 * status callback that this installs on the SSL's current SSL_CTX. This is how an OCSP response
 * is set while OpenSSL is processing the ClientHello, where setting it directly has no effect. A
 * null `response` removes one stored before. Returns 1 on success, and 0 on failure.
 */
int bssl_compat_set_deferred_ocsp_response(SSL* ssl, const uint8_t* response, size_t response_len);

#endif // BSSL_COMPAT_SSL_SET_OCSP_RESPONSE_H
