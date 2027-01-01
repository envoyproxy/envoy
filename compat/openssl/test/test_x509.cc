#include <gtest/gtest.h>
#include <openssl/asn1.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <time.h>

#include "certs/root_ca_cert.pem.h"
#include "certs/server_1_cert.pem.h"
#include "crypto/test/test_util.h"

TEST(X509Test, test_X509_NAME_digest) {
  bssl::UniquePtr<BIO> bio{BIO_new_mem_buf(server_1_cert_pem_str, strlen(server_1_cert_pem_str))};
  ASSERT_TRUE(bio);
  bssl::UniquePtr<X509> cert{PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr)};
  ASSERT_TRUE(cert);
  X509_NAME* sn{X509_get_subject_name(cert.get())};
  ASSERT_TRUE(sn);

  uint8_t buf[EVP_MAX_MD_SIZE];
  unsigned len;

  ASSERT_EQ(1, X509_NAME_digest(sn, EVP_sha256(), buf, &len));
  ASSERT_EQ(32, len);

  uint8_t expected[]{0x19, 0x27, 0x3b, 0xb5, 0x60, 0x9c, 0xa4, 0x45, 0x9e, 0xa8, 0x73,
                     0x0d, 0x7f, 0x5f, 0xb5, 0xf1, 0xd3, 0x5c, 0x06, 0xad, 0x3d, 0x2b,
                     0x94, 0x98, 0x1c, 0x65, 0xb8, 0x76, 0x8d, 0xee, 0x15, 0xed};

  ASSERT_EQ(Bytes(expected), Bytes(buf, len));
}

TEST(X509Test, test_X509_get_X509_PUBKEY) {
  bssl::UniquePtr<BIO> bio{BIO_new_mem_buf(server_1_cert_pem_str, strlen(server_1_cert_pem_str))};
  ASSERT_TRUE(bio);
  bssl::UniquePtr<X509> cert{PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr)};
  ASSERT_TRUE(cert);
  X509_PUBKEY* pubkey{X509_get_X509_PUBKEY(cert.get())};
  ASSERT_TRUE(pubkey);
  bssl::UniquePtr<EVP_PKEY> pkey{X509_PUBKEY_get(pubkey)};
  ASSERT_TRUE(pkey);
  ASSERT_EQ(EVP_PKEY_RSA, EVP_PKEY_id(pkey.get()));
}

TEST(X509Test, test_X509_digest) {
  bssl::UniquePtr<BIO> bio{BIO_new_mem_buf(server_1_cert_pem_str, strlen(server_1_cert_pem_str))};
  ASSERT_TRUE(bio);
  bssl::UniquePtr<X509> cert{PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr)};
  ASSERT_TRUE(cert);

  uint8_t buf[EVP_MAX_MD_SIZE];
  unsigned len;

  ASSERT_EQ(1, X509_digest(cert.get(), EVP_sha256(), buf, &len));
  ASSERT_EQ(32, len);

  uint8_t expected[]{0xc3, 0x49, 0x59, 0xa8, 0x3b, 0x10, 0xa2, 0xef, 0x91, 0xe5, 0x30,
                     0x3f, 0x63, 0xdb, 0xbd, 0x1b, 0xfd, 0x63, 0xc7, 0xf6, 0x6a, 0x75,
                     0xbb, 0x9f, 0x43, 0x4a, 0x77, 0xad, 0x9d, 0x9a, 0xfc, 0x09};

  ASSERT_EQ(Bytes(expected), Bytes(buf, len));
}

TEST(X509Test, test_i2d_X509_PUBKEY) {
  bssl::UniquePtr<BIO> bio{BIO_new_mem_buf(server_1_cert_pem_str, strlen(server_1_cert_pem_str))};
  ASSERT_TRUE(bio);

  bssl::UniquePtr<X509> cert{PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr)};
  ASSERT_TRUE(cert);

  X509_PUBKEY* pubkey{X509_get_X509_PUBKEY(cert.get())};
  ASSERT_TRUE(pubkey);

  uint8_t* bytes{nullptr};
  const int len = i2d_X509_PUBKEY(pubkey, &bytes);
  ASSERT_TRUE(bytes);
  ASSERT_EQ(len, 294);

  OPENSSL_free(bytes);
}

TEST(X509Test, test_X509_dup_ref) {
  EXPECT_EQ(nullptr, X509_dup_ref(nullptr));

  bssl::UniquePtr<X509> cert{X509_new()};
  ASSERT_TRUE(cert);
  bssl::UniquePtr<X509> ref{X509_dup_ref(cert.get())};
  ASSERT_EQ(cert.get(), ref.get());

  // The reference keeps the object alive.
  cert.reset();
  EXPECT_NE(nullptr, X509_get_subject_name(ref.get()));
}

TEST(X509Test, test_X509_CRL_dup_ref) {
  EXPECT_EQ(nullptr, X509_CRL_dup_ref(nullptr));

  static const char crl_pem[] = R"(
-----BEGIN X509 CRL-----
MIGVMD0wCgYIKoZIzj0EAwIwDzENMAsGA1UEAwwEVGVzdBcNMjYxMjE4MTgyNjM4
WhgPMjEyNjExMjQxODI2MzhaMAoGCCqGSM49BAMCA0gAMEUCIEBKbIG0yae4QLWO
cATOPq+wRTUP+9ESeJGhOiyoDbXcAiEAp4/yGHk9Y9rvhFpM+Fen45OrIHvzYkOy
qSBPk4BsiMw=
-----END X509 CRL-----
)";
  bssl::UniquePtr<BIO> bio{BIO_new_mem_buf(crl_pem, strlen(crl_pem))};
  ASSERT_TRUE(bio);
  bssl::UniquePtr<X509_CRL> crl{PEM_read_bio_X509_CRL(bio.get(), nullptr, nullptr, nullptr)};
  ASSERT_TRUE(crl);
  bssl::UniquePtr<X509_CRL> ref{X509_CRL_dup_ref(crl.get())};
  ASSERT_EQ(crl.get(), ref.get());

  crl.reset();
  EXPECT_NE(nullptr, X509_CRL_get_issuer(ref.get()));
}

TEST(X509Test, test_X509_chain_up_ref) {
  EXPECT_EQ(nullptr, X509_chain_up_ref(nullptr));

  bssl::UniquePtr<STACK_OF(X509)> chain{sk_X509_new_null()};
  ASSERT_TRUE(chain);
  X509* cert = X509_new();
  ASSERT_TRUE(cert);
  ASSERT_TRUE(sk_X509_push(chain.get(), cert));

  bssl::UniquePtr<STACK_OF(X509)> copy{X509_chain_up_ref(chain.get())};
  ASSERT_TRUE(copy);
  ASSERT_NE(chain.get(), copy.get());
  ASSERT_EQ(1, sk_X509_num(copy.get()));
  EXPECT_EQ(cert, sk_X509_value(copy.get(), 0));

  // Freeing the original chain and its certificate leaves the copy usable.
  sk_X509_pop_free(chain.release(), X509_free);
  EXPECT_NE(nullptr, X509_get_subject_name(sk_X509_value(copy.get(), 0)));
  sk_X509_pop_free(copy.release(), X509_free);
}

TEST(X509Test, test_X509_cmp_current_time) {
  const time_t now = time(nullptr);

  // Times two hours either side of now, well away from any boundary.
  ASN1_TIME* past = ASN1_TIME_set(nullptr, now - 2 * 60 * 60);
  ASN1_TIME* future = ASN1_TIME_set(nullptr, now + 2 * 60 * 60);
  ASSERT_TRUE(past);
  ASSERT_TRUE(future);

  EXPECT_GT(0, X509_cmp_current_time(past));
  EXPECT_LT(0, X509_cmp_current_time(future));

  ASN1_TIME_free(past);
  ASN1_TIME_free(future);
}

TEST(X509Test, test_X509_VERIFY_PARAM_set_time) {
  bssl::UniquePtr<BIO> bio{BIO_new_mem_buf(server_1_cert_pem_str, strlen(server_1_cert_pem_str))};
  ASSERT_TRUE(bio);
  bssl::UniquePtr<X509> cert{PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr)};
  ASSERT_TRUE(cert);

  bssl::UniquePtr<BIO> ca_bio{BIO_new_mem_buf(root_ca_cert_pem_str, strlen(root_ca_cert_pem_str))};
  ASSERT_TRUE(ca_bio);
  bssl::UniquePtr<X509> ca{PEM_read_bio_X509(ca_bio.get(), nullptr, nullptr, nullptr)};
  ASSERT_TRUE(ca);

  // server_1_cert is valid 2025-06-16 to 2027-06-16.
  const time_t kValidTime = 1767225600;   // 2026-01-01T00:00:00Z
  const time_t kExpiredTime = 1830297600; // 2028-01-01T00:00:00Z

  // Also exercise the same setter on an SSL_CTX's param, the way Envoy's
  // SPIFFE validator pins the verification time.
  {
    bssl::UniquePtr<SSL_CTX> ssl_ctx{SSL_CTX_new(TLS_method())};
    ASSERT_TRUE(ssl_ctx);
    X509_VERIFY_PARAM* ssl_param{SSL_CTX_get0_param(ssl_ctx.get())};
    ASSERT_TRUE(ssl_param);
    X509_VERIFY_PARAM_set_time(ssl_param, kValidTime);
  }

  // The pinned time takes effect: within validity the chain verifies, past
  // the notAfter date it does not.
  auto verify_at = [&](time_t t) -> int {
    bssl::UniquePtr<X509_STORE> store{X509_STORE_new()};
    EXPECT_TRUE(store);
    EXPECT_EQ(1, X509_STORE_add_cert(store.get(), ca.get()));
    X509_VERIFY_PARAM* param{X509_STORE_get0_param(store.get())};
    EXPECT_TRUE(param);
    X509_VERIFY_PARAM_set_time(param, t);
    X509_VERIFY_PARAM_set_flags(param, 0x2); // X509_V_FLAG_USE_CHECK_TIME

    bssl::UniquePtr<X509_STORE_CTX> cctx{X509_STORE_CTX_new()};
    EXPECT_TRUE(cctx);
    EXPECT_EQ(1, X509_STORE_CTX_init(cctx.get(), store.get(), cert.get(), nullptr));
    return X509_verify_cert(cctx.get());
  };

  EXPECT_EQ(1, verify_at(kValidTime));
  EXPECT_EQ(0, verify_at(kExpiredTime));
}

TEST(X509Test, test_X509_CRL_digest) {
  static const char crl_pem[] = R"(
-----BEGIN X509 CRL-----
MIGVMD0wCgYIKoZIzj0EAwIwDzENMAsGA1UEAwwEVGVzdBcNMjYxMjE4MTgyNjM4
WhgPMjEyNjExMjQxODI2MzhaMAoGCCqGSM49BAMCA0gAMEUCIEBKbIG0yae4QLWO
cATOPq+wRTUP+9ESeJGhOiyoDbXcAiEAp4/yGHk9Y9rvhFpM+Fen45OrIHvzYkOy
qSBPk4BsiMw=
-----END X509 CRL-----
)";
  bssl::UniquePtr<BIO> bio{BIO_new_mem_buf(crl_pem, strlen(crl_pem))};
  ASSERT_TRUE(bio);
  bssl::UniquePtr<X509_CRL> crl{PEM_read_bio_X509_CRL(bio.get(), nullptr, nullptr, nullptr)};
  ASSERT_TRUE(crl);

  uint8_t buf[EVP_MAX_MD_SIZE];
  unsigned len;
  ASSERT_EQ(1, X509_CRL_digest(crl.get(), EVP_sha256(), buf, &len));
  ASSERT_EQ(32, len);

  // The digest is deterministic for a fixed CRL.
  uint8_t buf2[EVP_MAX_MD_SIZE];
  unsigned len2;
  ASSERT_EQ(1, X509_CRL_digest(crl.get(), EVP_sha256(), buf2, &len2));
  ASSERT_EQ(len, len2);
  EXPECT_EQ(Bytes(buf, len), Bytes(buf2, len2));
}
