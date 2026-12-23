#include <openssl/asn1.h>
#include <ossl.h>

extern "C" const uint8_t* ASN1_STRING_data(const ASN1_STRING* str) {
  return ossl.ossl_ASN1_STRING_data(const_cast<ASN1_STRING*>(str));
}
