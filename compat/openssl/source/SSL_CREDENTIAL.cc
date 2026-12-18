#include "SSL_CREDENTIAL.h"

#include <openssl/ssl.h>
#include <ossl.h>

#include <algorithm>
#include <memory>
#include <optional>

#include "SSL_set_ocsp_response.h"

namespace {

// The credentials added to an SSL, stored in its ex_data.
struct CredentialState {
  std::vector<bssl::UniquePtr<SSL_CREDENTIAL>> credentials;
  const SSL_CREDENTIAL* selected{nullptr};
  // The client's cipher suites, saved by bssl_compat_save_client_cipher_suites().
  std::vector<uint8_t> client_cipher_suites;
};

int credentialStateIndex() {
  static const int index{ossl.ossl_SSL_get_ex_new_index(
      0, nullptr, nullptr, nullptr, +[](void*, void* ptr, CRYPTO_EX_DATA*, int, long, void*) {
        delete static_cast<CredentialState*>(ptr);
      })};
  return index;
}

CredentialState* credentialState(const SSL* ssl) {
  return static_cast<CredentialState*>(
      ossl.ossl_SSL_get_ex_data(const_cast<SSL*>(ssl), credentialStateIndex()));
}

CredentialState* getOrCreateCredentialState(SSL* ssl) {
  if (CredentialState* state = credentialState(ssl)) {
    return state;
  }
  auto state = std::make_unique<CredentialState>();
  if (ossl.ossl_SSL_set_ex_data(ssl, credentialStateIndex(), state.get()) != 1) {
    return nullptr;
  }
  return state.release(); // The SSL's ex_data took ownership
}

enum class KeyType { Rsa, Ec, Ed25519, MlDsa44, MlDsa65, MlDsa87, Unsupported };

struct KeyInfo {
  KeyType type{KeyType::Unsupported};
  // The curve of an EC key.
  int curve_nid{ossl_NID_undef};
};

KeyInfo keyInfo(EVP_PKEY* key) {
  KeyInfo info;
  if (ossl.ossl_EVP_PKEY_is_a(key, "RSA")) {
    info.type = KeyType::Rsa;
  } else if (ossl.ossl_EVP_PKEY_is_a(key, "EC")) {
    info.type = KeyType::Ec;
    char name[80];
    size_t name_len = 0;
    if (ossl.ossl_EVP_PKEY_get_group_name(key, name, sizeof(name), &name_len) == 1) {
      info.curve_nid = ossl.ossl_OBJ_txt2nid(name);
      if (info.curve_nid == ossl_NID_undef) {
        info.curve_nid = ossl.ossl_EC_curve_nist2nid(name);
      }
    }
  } else if (ossl.ossl_EVP_PKEY_is_a(key, "ED25519")) {
    info.type = KeyType::Ed25519;
  } else if (ossl.ossl_EVP_PKEY_is_a(key, "ML-DSA-44")) {
    info.type = KeyType::MlDsa44;
  } else if (ossl.ossl_EVP_PKEY_is_a(key, "ML-DSA-65")) {
    info.type = KeyType::MlDsa65;
  } else if (ossl.ossl_EVP_PKEY_is_a(key, "ML-DSA-87")) {
    info.type = KeyType::MlDsa87;
  }
  return info;
}

// What the client supports, from its ClientHello.
struct PeerInfo {
  uint16_t version{0};
  // The client's signature algorithms, or nullopt if they aren't known, since OpenSSL doesn't
  // keep them when resuming a session.
  std::optional<std::vector<uint16_t>> sigalgs;
  // The NIDs of the client's supported groups, or nullopt if they aren't known, since OpenSSL
  // doesn't keep them when resuming a TLS 1.2 session.
  std::optional<std::vector<int>> group_nids;
  // Whether the client and the server share a group for ECDHE.
  bool has_ecdhe_group{false};
  // The cipher suites of the client that the server also has, for TLS 1.2 and below.
  std::vector<const SSL_CIPHER*> ciphers;
};

PeerInfo peerInfo(SSL* ssl, const CredentialState& state) {
  PeerInfo peer;
  peer.version = ossl.ossl_SSL_version(ssl);
  const bool resumed = ossl.ossl_SSL_session_reused(ssl);

  if (!resumed) {
    std::vector<uint16_t> sigalgs;
    const int num_sigalgs =
        ossl.ossl_SSL_get_sigalgs(ssl, 0, nullptr, nullptr, nullptr, nullptr, nullptr);
    for (int i = 0; i < num_sigalgs; i++) {
      unsigned char sig = 0;
      unsigned char hash = 0;
      if (ossl.ossl_SSL_get_sigalgs(ssl, i, nullptr, nullptr, nullptr, &sig, &hash) != 0) {
        sigalgs.push_back(static_cast<uint16_t>((hash << 8) | sig));
      }
    }
    if (sigalgs.empty() && peer.version == TLS1_2_VERSION) {
      // A client that sends no signature_algorithms extension supports SHA-1, as in BoringSSL's
      // tls1_choose_signature_algorithm(). See RFC 5246, section 7.4.1.4.1.
      sigalgs = {SSL_SIGN_RSA_PKCS1_SHA1, SSL_SIGN_ECDSA_SHA1};
    }
    peer.sigalgs = std::move(sigalgs);
  }

  if (!resumed || peer.version >= TLS1_3_VERSION) {
    std::vector<int> group_nids(std::max(static_cast<int>(ossl_SSL_get1_groups(ssl, nullptr)), 0));
    if (!group_nids.empty()) {
      ossl_SSL_get1_groups(ssl, group_nids.data());
    }
    peer.group_nids = std::move(group_nids);
    peer.has_ecdhe_group = ossl_SSL_get_shared_group(ssl, -1) > 0;
  } else {
    peer.has_ecdhe_group = true;
  }

  if (peer.version < TLS1_3_VERSION) {
    const std::vector<uint8_t>& client_ciphers = state.client_cipher_suites;
    STACK_OF(SSL_CIPHER)* server_ciphers = SSL_get_ciphers(ssl);
    for (size_t i = 0; i + 1 < client_ciphers.size(); i += 2) {
      const SSL_CIPHER* cipher = ossl.ossl_SSL_CIPHER_find(ssl, client_ciphers.data() + i);
      if (cipher == nullptr || SSL_CIPHER_get_min_version(cipher) > peer.version) {
        continue;
      }
      for (size_t j = 0; j < sk_SSL_CIPHER_num(server_ciphers); j++) {
        if (ossl.ossl_SSL_CIPHER_get_id(sk_SSL_CIPHER_value(server_ciphers, j)) ==
            ossl.ossl_SSL_CIPHER_get_id(cipher)) {
          peer.ciphers.push_back(cipher);
          break;
        }
      }
    }
  }
  return peer;
}

// Whether `key` can sign with `sigalg` at `version`, as in BoringSSL's
// ssl_pkey_supports_algorithm().
bool keySupportsSigalg(const KeyInfo& key, uint16_t sigalg, uint16_t version) {
  const bool tls13 = version >= TLS1_3_VERSION;
  switch (sigalg) {
  case SSL_SIGN_RSA_PKCS1_SHA1:
  case SSL_SIGN_RSA_PKCS1_SHA256:
  case SSL_SIGN_RSA_PKCS1_SHA384:
  case SSL_SIGN_RSA_PKCS1_SHA512:
    return key.type == KeyType::Rsa && !tls13;
  case SSL_SIGN_RSA_PSS_RSAE_SHA256:
  case SSL_SIGN_RSA_PSS_RSAE_SHA384:
  case SSL_SIGN_RSA_PSS_RSAE_SHA512:
    return key.type == KeyType::Rsa;
  case SSL_SIGN_ECDSA_SHA1:
    return key.type == KeyType::Ec && !tls13;
  // In TLS 1.3, an ECDSA signature algorithm is only for keys on its curve.
  case SSL_SIGN_ECDSA_SECP256R1_SHA256:
    return key.type == KeyType::Ec && (!tls13 || key.curve_nid == ossl_NID_X9_62_prime256v1);
  case SSL_SIGN_ECDSA_SECP384R1_SHA384:
    return key.type == KeyType::Ec && (!tls13 || key.curve_nid == ossl_NID_secp384r1);
  case SSL_SIGN_ECDSA_SECP521R1_SHA512:
    return key.type == KeyType::Ec && (!tls13 || key.curve_nid == ossl_NID_secp521r1);
  case SSL_SIGN_ED25519:
    return key.type == KeyType::Ed25519;
  case SSL_SIGN_ML_DSA_44:
    return key.type == KeyType::MlDsa44 && tls13;
  case SSL_SIGN_ML_DSA_65:
    return key.type == KeyType::MlDsa65 && tls13;
  case SSL_SIGN_ML_DSA_87:
    return key.type == KeyType::MlDsa87 && tls13;
  default:
    return false;
  }
}

// Whether the client supports a signature algorithm for `key`, as in BoringSSL's
// tls1_choose_signature_algorithm().
bool canSign(const KeyInfo& key, const PeerInfo& peer) {
  if (peer.version < TLS1_2_VERSION) {
    // TLS 1.0 and 1.1 always sign with RSA or ECDSA, without negotiating it.
    return key.type == KeyType::Rsa || key.type == KeyType::Ec;
  }
  if (!peer.sigalgs.has_value()) {
    return true;
  }
  return std::any_of(peer.sigalgs->begin(), peer.sigalgs->end(),
                     [&](uint16_t sigalg) { return keySupportsSigalg(key, sigalg, peer.version); });
}

// Whether the client can use `credential`, as in BoringSSL's TLS 1.3 credential check and TLS 1.2
// choose_params(). Unlike BoringSSL, a TLS 1.2 RSA credential needs a signature algorithm for
// static RSA key exchange too, as OpenSSL requires one for any cipher suite with a certificate.
bool credentialUsable(const SSL_CREDENTIAL& credential, const PeerInfo& peer) {
  const KeyInfo key = keyInfo(credential.private_key.get());
  if (!canSign(key, peer)) {
    return false;
  }
  if (peer.version >= TLS1_3_VERSION) {
    return true;
  }

  // A TLS 1.2 ECDSA key must be on a curve that the client supports.
  if (key.type == KeyType::Ec && peer.group_nids.has_value() &&
      std::find(peer.group_nids->begin(), peer.group_nids->end(), key.curve_nid) ==
          peer.group_nids->end()) {
    return false;
  }

  // There must be a cipher suite for the key.
  return std::any_of(peer.ciphers.begin(), peer.ciphers.end(), [&](const SSL_CIPHER* cipher) {
    const int kx = ossl.ossl_SSL_CIPHER_get_kx_nid(cipher);
    const int auth = ossl.ossl_SSL_CIPHER_get_auth_nid(cipher);
    const bool kx_ok = (kx == ossl_NID_kx_ecdhe && peer.has_ecdhe_group) ||
                       (kx == ossl_NID_kx_rsa && key.type == KeyType::Rsa);
    // Ed25519 keys in TLS 1.2 use the ECDSA cipher suites.
    const bool auth_ok =
        (auth == ossl_NID_auth_rsa && key.type == KeyType::Rsa) ||
        (auth == ossl_NID_auth_ecdsa && (key.type == KeyType::Ec || key.type == KeyType::Ed25519));
    return kx_ok && auth_ok;
  });
}

bool applyCredential(SSL* ssl, const SSL_CREDENTIAL& credential) {
  if (ossl.ossl_SSL_use_cert_and_key(
          ssl, credential.leaf.get(), credential.private_key.get(),
          reinterpret_cast<ossl_STACK_OF(ossl_X509)*>(credential.intermediates.get()), 1) != 1) {
    return false;
  }
  return bssl_compat_set_deferred_ocsp_response(
             ssl, credential.has_ocsp_response ? credential.ocsp_response.data() : nullptr,
             credential.ocsp_response.size()) == 1;
}

} // namespace

bool bssl_compat_add_credential(SSL* ssl, SSL_CREDENTIAL* credential) {
  if (credential == nullptr || credential->leaf == nullptr || credential->private_key == nullptr) {
    return false;
  }
  CredentialState* state = getOrCreateCredentialState(ssl);
  if (state == nullptr) {
    return false;
  }
  credential->references++;
  state->credentials.emplace_back(credential);
  return true;
}

void bssl_compat_clear_credentials(SSL* ssl) {
  if (CredentialState* state = credentialState(ssl)) {
    state->credentials.clear();
    state->selected = nullptr;
  }
}

void bssl_compat_save_client_cipher_suites(SSL* ssl, const uint8_t* cipher_suites, size_t len,
                                           bool pending) {
  if (CredentialState* state = pending ? getOrCreateCredentialState(ssl) : credentialState(ssl)) {
    state->client_cipher_suites.assign(cipher_suites, cipher_suites + len);
  }
}

const SSL_CREDENTIAL* bssl_compat_selected_credential(const SSL* ssl) {
  const CredentialState* state = credentialState(ssl);
  return state != nullptr ? state->selected : nullptr;
}

bool bssl_compat_apply_credentials(SSL* ssl, int* out_alert) {
  CredentialState* state = credentialState(ssl);
  if (state == nullptr || state->credentials.empty()) {
    return true;
  }

  const PeerInfo peer = peerInfo(ssl, *state);
  for (const bssl::UniquePtr<SSL_CREDENTIAL>& credential : state->credentials) {
    if (credentialUsable(*credential, peer)) {
      if (!applyCredential(ssl, *credential)) {
        *out_alert = SSL_AD_INTERNAL_ERROR;
        return false;
      }
      state->selected = credential.get();
      return true;
    }
  }
  *out_alert = SSL_AD_HANDSHAKE_FAILURE;
  return false;
}
