#include <array>
#include <cstdint>
#include <string>

#include "test/test_common/environment.h"

#include "contrib/cryptomb/private_key_providers/source/ipp_crypto_impl.h"
#include "gtest/gtest.h"
#include "openssl/bn.h"
#include "openssl/ec_key.h"
#include "openssl/ecdsa.h"
#include "openssl/evp.h"
#include "openssl/pem.h"
#include "openssl/rsa.h"

namespace Envoy {
namespace Extensions {
namespace PrivateKeyMethodProvider {
namespace CryptoMb {
namespace {

class IppCryptoTest : public testing::Test {
protected:
  void SetUp() override {
    if (!ipp_.mbxIsCryptoMbApplicable(0)) {
      GTEST_SKIP() << "CPU does not support CryptoMb";
    }
  }

  bssl::UniquePtr<EVP_PKEY> loadKey(const std::string& filename) {
    const std::string pem = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
        "{{ test_rundir }}/contrib/cryptomb/private_key_providers/test/test_data/" + filename));
    bssl::UniquePtr<BIO> bio(BIO_new_mem_buf(pem.data(), pem.size()));
    return bssl::UniquePtr<EVP_PKEY>(PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr));
  }

  IppCryptoImpl ipp_;
};

TEST_F(IppCryptoTest, RsaPrivateAndPublicOperations) {
  auto key = loadKey("rsa-2048.pem");
  ASSERT_NE(key, nullptr);
  RSA* rsa = EVP_PKEY_get0_RSA(key.get());
  ASSERT_NE(rsa, nullptr);
  const BIGNUM *n, *e, *p, *q, *dp, *dq, *iq;
  RSA_get0_key(rsa, &n, &e, nullptr);
  RSA_get0_factors(rsa, &p, &q);
  RSA_get0_crt_params(rsa, &dp, &dq, &iq);

  constexpr uint32_t lanes = 8;
  constexpr size_t size = 256;
  ASSERT_EQ(RSA_size(rsa), size);
  std::array<uint8_t, size> input{};
  input.back() = 42;
  for (const uint32_t batch : {1U, 2U, 4U, 8U}) {
    std::array<std::array<uint8_t, size>, lanes> signatures{}, recovered{};
    std::array<const uint8_t*, lanes> inputs{}, signed_inputs{};
    std::array<uint8_t*, lanes> outputs{}, verified{};
    std::array<const BIGNUM*, lanes> ps{}, qs{}, dps{}, dqs{}, iqs{}, es{}, ns{};

    for (uint32_t i = 0; i < batch; ++i) {
      inputs[i] = input.data();
      outputs[i] = signatures[i].data();
      signed_inputs[i] = signatures[i].data();
      verified[i] = recovered[i].data();
      ps[i] = p;
      qs[i] = q;
      dps[i] = dp;
      dqs[i] = dq;
      iqs[i] = iq;
      es[i] = e;
      ns[i] = n;
    }

    const uint32_t private_status =
        ipp_.mbxRsaPrivateCrtSslMb8(inputs.data(), outputs.data(), ps.data(), qs.data(), dps.data(),
                                    dqs.data(), iqs.data(), 2048);
    for (uint32_t i = 0; i < batch; ++i) {
      ASSERT_TRUE(ipp_.mbxGetSts(private_status, i)) << "batch " << batch << ", lane " << i;
    }

    const uint32_t public_status =
        ipp_.mbxRsaPublicSslMb8(signed_inputs.data(), verified.data(), es.data(), ns.data(), 2048);
    for (uint32_t i = 0; i < batch; ++i) {
      ASSERT_TRUE(ipp_.mbxGetSts(public_status, i)) << "batch " << batch << ", lane " << i;
      EXPECT_EQ(recovered[i], input);
      // Verify against BoringSSL independently of the IPP Crypto public operation.
      std::array<uint8_t, size> reference{};
      size_t reference_size = 0;
      ASSERT_EQ(RSA_verify_raw(rsa, &reference_size, reference.data(), reference.size(),
                               signatures[i].data(), signatures[i].size(), RSA_NO_PADDING),
                1);
      EXPECT_EQ(reference_size, size);
      EXPECT_EQ(reference, input);
    }
  }
}

TEST_F(IppCryptoTest, EcdsaP256Signing) {
  auto key = loadKey("ecdsa-p256.pem");
  ASSERT_NE(key, nullptr);
  EC_KEY* ec = EVP_PKEY_get0_EC_KEY(key.get());
  ASSERT_NE(ec, nullptr);
  // Fixed test-only nonce and digest keep the regression test deterministic.
  bssl::UniquePtr<BIGNUM> nonce(BN_new());
  ASSERT_EQ(BN_set_word(nonce.get(), 2), 1);
  std::array<uint8_t, 32> digest{};
  digest.back() = 42;
  std::array<uint8_t, 32> r{}, s{};
  std::array<uint8_t*, 8> rs{}, ss{};
  std::array<const uint8_t*, 8> digests{};
  std::array<const BIGNUM*, 8> nonces{}, private_keys{};
  rs[0] = r.data();
  ss[0] = s.data();
  digests[0] = digest.data();
  nonces[0] = nonce.get();
  private_keys[0] = EC_KEY_get0_private_key(ec);

  const uint32_t status = ipp_.mbxNistp256EcdsaSignSslMb8(rs.data(), ss.data(), digests.data(),
                                                          nonces.data(), private_keys.data());
  ASSERT_TRUE(ipp_.mbxGetSts(status, 0));

  bssl::UniquePtr<BIGNUM> sig_r(BN_bin2bn(r.data(), r.size(), nullptr));
  bssl::UniquePtr<BIGNUM> sig_s(BN_bin2bn(s.data(), s.size(), nullptr));
  bssl::UniquePtr<ECDSA_SIG> sig(ECDSA_SIG_new());
  ASSERT_NE(sig_r, nullptr);
  ASSERT_NE(sig_s, nullptr);
  ASSERT_NE(sig, nullptr);
  ASSERT_EQ(ECDSA_SIG_set0(sig.get(), sig_r.release(), sig_s.release()), 1);
  EXPECT_EQ(ECDSA_do_verify(digest.data(), digest.size(), sig.get(), ec), 1);
}

} // namespace
} // namespace CryptoMb
} // namespace PrivateKeyMethodProvider
} // namespace Extensions
} // namespace Envoy
