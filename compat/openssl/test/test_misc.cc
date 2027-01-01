#include <gtest/gtest.h>
#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/digest.h>
#include <openssl/ec_key.h>
#include <openssl/ecdsa.h>
#include <openssl/nid.h>
#include <openssl/obj.h>

TEST(MiscTest, test_UniquePtr_ASN1_OBJECT) { bssl::UniquePtr<ASN1_OBJECT> p; }

TEST(MiscTest, test_UniquePtr_EC_KEY) { bssl::UniquePtr<EC_KEY> p; }

TEST(MiscTest, test_UniquePtr_EVP_MD_CTX) { bssl::UniquePtr<EVP_MD_CTX> p; }

TEST(MiscTest, test_UniquePtr_ECDSA_SIG) { bssl::UniquePtr<ECDSA_SIG> p; }

TEST(MiscTest, test_BIO_dup_ref) {
  EXPECT_EQ(nullptr, BIO_dup_ref(nullptr));

  bssl::UniquePtr<BIO> bio{BIO_new(BIO_s_mem())};
  ASSERT_TRUE(bio);
  bssl::UniquePtr<BIO> ref{BIO_dup_ref(bio.get())};
  ASSERT_EQ(bio.get(), ref.get());

  // The reference keeps the object alive.
  bio.reset();
  EXPECT_EQ(3, BIO_write(ref.get(), "abc", 3));
  EXPECT_EQ(3, BIO_pending(ref.get()));
}

TEST(MiscTest, test_BIO_number_read) {
  bssl::UniquePtr<BIO> bio{BIO_new(BIO_s_mem())};
  ASSERT_TRUE(bio);

  EXPECT_EQ(0u, BIO_number_read(bio.get()));

  ASSERT_EQ(3, BIO_write(bio.get(), "abc", 3));
  char buf[3];
  ASSERT_EQ(2, BIO_read(bio.get(), buf, 2));
  EXPECT_EQ(2u, BIO_number_read(bio.get()));
  ASSERT_EQ(1, BIO_read(bio.get(), buf, 1));
  EXPECT_EQ(3u, BIO_number_read(bio.get()));
}

TEST(MiscTest, test_OBJ_nid2sn) {
  EXPECT_STREQ("SHA256", OBJ_nid2sn(NID_sha256));
  EXPECT_STREQ("rsaEncryption", OBJ_nid2sn(NID_rsaEncryption));
  EXPECT_EQ(nullptr, OBJ_nid2sn(-1));
}
