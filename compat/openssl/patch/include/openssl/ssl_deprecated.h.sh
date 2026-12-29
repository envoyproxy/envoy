#!/bin/bash

set -euo pipefail

uncomment.sh "$1" --comment -h \
  --uncomment-func-decl OPENSSL_init_ssl \
  --uncomment-func-decl SSL_set1_curves_list \
  --uncomment-func-decl SSL_set1_sigalgs_list \
  --uncomment-func-decl SSL_get_compliance_policy \
  --uncomment-macro SSL_set_app_data \
  --uncomment-func-decl SSL_get1_session \
  --uncomment-func-decl SSL_get_version \
  --uncomment-func-decl SSL_get_session \
  --uncomment-macro SSL_get_cipher_name \
  --uncomment-macro SSL_get_app_data \
  --uncomment-func-decl SSL_CTX_check_private_key \
  --uncomment-func-decl SSL_CTX_set_tmp_ecdh \
  --uncomment-func-decl SSL_CTX_set1_curves_list \
  --uncomment-macro SSL_CTX_set_app_data \
  --uncomment-macro SSL_CTX_get_app_data \
  --uncomment-func-decl SSL_CIPHER_get_name \
  --uncomment-func-decl SSL_CIPHER_get_id \
  --uncomment-func-decl SSL_state_string \
  --uncomment-func-decl SSL_get_curve_id \
  --uncomment-func-decl SSL_get_curve_name \
  --uncomment-macro 'SSL_CURVE_SECP[0-9]*R1' \
  --uncomment-macro 'SSL_CURVE_X25519' \
  --uncomment-func-decl TLS_server_method \
  --uncomment-func-decl TLS_client_method \
  --uncomment-func-decl i2d_SSL_SESSION \
  --uncomment-func-decl d2i_SSL_SESSION \
  --uncomment-func-decl SSL_CTX_set1_sigalgs_list \
  --uncomment-func-decl SSL_CTX_set_tlsext_status_cb \
  --uncomment-func-decl SSL_get_all_version_names \
  --uncomment-func-decl SSL_get_all_curve_names \
  --uncomment-enum ssl_compliance_policy_t \
  --uncomment-func-decl SSL_CTX_set_compliance_policy \
  --uncomment-func-decl SSL_set_compliance_policy \
  --uncomment-func-decl SSL_CIPHER_get_version \
  --uncomment-func-decl SSL_clear \
  --uncomment-macro-redef 'SSL_OP_[[:alnum:]_]*' \
  --uncomment-macro-redef 'SSL_MODE_[[:alnum:]_]*' \
  --uncomment-macro 'SSL_SIGN_[[:alnum:]_]*' \
  --uncomment-macro-redef 'SSL_VERIFY_[[:alnum:]_]*' \
  --uncomment-macro-redef 'SSL_R_[[:alnum:]_]*'
