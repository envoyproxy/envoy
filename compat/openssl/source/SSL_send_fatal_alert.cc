#include <openssl/ssl.h>

#include "log.h"

extern "C" int SSL_send_fatal_alert(SSL* ssl, uint8_t alert) {
  // There is no public OpenSSL API to send an alert on an established
  // connection. Return an error. Callers that close the connection on failure
  // still shut down TLS cleanly, sending a close_notify to the peer.
  return -1;
}
