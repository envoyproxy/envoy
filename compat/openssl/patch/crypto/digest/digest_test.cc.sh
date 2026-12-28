#!/bin/bash

set -euo pipefail

uncomment.sh "$1" \
  --comment-regex '^const MD sha512_256' \
  --comment-regex '^const MD blake2b256' \
  --comment-regex '^const MD sha3_256' \
  --comment-regex '^const MD sha3_384' \
  --comment-regex '^const MD sha3_512' \
  --comment-regex '^const MD shake128' \
  --comment-regex '^const MD shake256' \
  --comment-regex-range '^const MD turboshake128' ';\s*$' \
  --comment-regex-range '^const MD turboshake256' ';\s*$' \
  --comment-regex-range '^\s*// SHA3-256 tests' '"8f"},\s*$' \
  --comment-regex-range '^struct XOFTestVector' '^ *});' \
  --comment-gtest-func DigestTest NonXOF \
  --comment-regex-range '^\s*// SHA-512-256 tests' '^$' \
  --comment-regex-range '^\s*// BLAKE2b-256 tests' '},\s*$' \
  --comment-gtest-func DigestTest Getters \
  --comment-gtest-func DigestTest ASN1 \
  --comment-gtest-func DigestTest TransformBlocks \
  --comment-gtest-func DigestTest Uninitialized \
