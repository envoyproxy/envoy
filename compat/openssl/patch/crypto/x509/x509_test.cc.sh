#!/bin/bash

set -euo pipefail

uncomment.sh "$1" --comment \
  --uncomment-regex '#include' \
  --comment-regex '#include\s*"internal\.h"' \
  --comment-regex '#include\s*<openssl/mldsa\.h>' \
  --uncomment-regex 'BSSL_NAMESPACE_BEGIN' \
  --uncomment-regex 'BSSL_NAMESPACE_END' \
  --uncomment-regex 'namespace\s*{\s*$' \
  --uncomment-regex '}\s*//\s*namespace\s*$' \
  --uncomment-func-impl CertFromPEM \
  --uncomment-func-impl CRLFromPEM \
  --uncomment-func-impl PrivateKeyFromPEM \
  --uncomment-func-impl CertsToStack \
  --uncomment-regex-range 'bssl::UniquePtr<STACK_OF(X509_CRL)> CRLsToStack(' '}' \
  --uncomment-regex '\(static \)\?const .* kReferenceTime =' \
  --uncomment-class X509VerifyTest \
  --uncomment-regex 'INSTANTIATE_TEST_SUITE_P(/\* no prefix \*/, X509VerifyTest, testing::Bool());' \
  --uncomment-gtest-func X509VerifyTest Basic \
  --uncomment-gtest-func X509VerifyTest VerifyThreads \
  --uncomment-gtest-func X509VerifyTest ManyNamesAndConstraints \
  --uncomment-func-impl MakeGeneralName \
  --uncomment-regex '\(static \)\?const uint64_t kTestCertSerial =' \
  --uncomment-static-func-impl ASN1IntegerFromU64 \
  --uncomment-regex-range 'bssl::UniquePtr<X509> MakeTestCert(' '}' \
  --uncomment-gtest-func-skip X509VerifyTest NameConstraints \
  --uncomment-gtest-func X509Test TestPSSBadParameters \
  --uncomment-gtest-func X509Test TestEd25519 \
  --uncomment-gtest-func X509Test X509NameSet \
  --uncomment-gtest-func X509VerifyTest NoBasicConstraintsCertSign \
  --uncomment-gtest-func X509VerifyTest NoBasicConstraintsNetscapeCA \
  --uncomment-gtest-func X509Test PEMX509Info \
  --uncomment-gtest-func-skip X509VerifyTest InvalidExtensions \
  --uncomment-gtest-func X509Test NullStore \
  --uncomment-gtest-func X509Test BasicConstraints \
  --uncomment-gtest-func X509Test AlgorithmParameters \
  --uncomment-gtest-func X509VerifyTest TrustedFirst \
  --uncomment-gtest-func-skip X509Test BER \
  --uncomment-func-impl MakeTestName \

for VAR in kCrossSigningRootPEM kRootCAPEM kRootCrossSignedPEM kIntermediatePEM kIntermediateSelfSignedPEM kLeafPEM kLeafNoKeyUsagePEM kForgeryPEM kBadPSSCertPEM kRSAKey kP256Key kBasicCRL kEd25519Cert kSANTypesRoot kNoBasicConstraintsCertSignIntermediate kNoBasicConstraintsCertSignLeaf kNoBasicConstraintsNetscapeCAIntermediate kNoBasicConstraintsNetscapeCALeaf kP256NoParam kP256NullParam kP256InvalidParam kRSANoParam kRSANullParam kRSAInvalidParam kConstructedBitString kConstructedOctetString kIndefiniteLength kNonZeroPadding kHighTagNumber kNonMinimalLengthSerial kNonMinimalLengthOuter kNonMinimalLengthSignature; do
  uncomment.sh "$1" --uncomment-regex-range '\(static\s*\)\?const\s*.*\<'$VAR'\[\]\s*=' '[^;]*;\s*$'
done

# Add [[maybe_unused]] to variables only used under #ifndef BSSL_COMPAT
sed -i 's/^static const char kP256InvalidParam/[[maybe_unused]] static const char kP256InvalidParam/' "$1"
sed -i 's/^static const char kRSAInvalidParam/[[maybe_unused]] static const char kRSAInvalidParam/' "$1"

# OpenSSL reports an exceeded depth limit as a missing issuer, as BoringSSL used to
uncomment.sh "$1" \
  --sed 's/\(depth >= [02] ? X509_V_OK : \)X509_V_ERR_CERT_CHAIN_TOO_LONG,/\1kDepthExceeded,/' \
  --sed '/^  for (int d : {-4, -3,/i\#ifdef BSSL_COMPAT\n  constexpr int kDepthExceeded = X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY;\n#else\n  constexpr int kDepthExceeded = X509_V_ERR_CERT_CHAIN_TOO_LONG;\n#endif'
