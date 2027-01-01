#pragma once

#include <openssl/safestack.h>

#include <array>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <string>
#include <vector>

#include "envoy/network/transport_socket.h"
#include "envoy/ssl/context.h"
#include "envoy/ssl/context_config.h"
#include "envoy/ssl/private_key/private_key.h"
#include "envoy/ssl/ssl_socket_extended_info.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats_macros.h"

#include "source/common/common/assert.h"
#include "source/common/common/matchers.h"
#include "source/common/stats/symbol_table.h"
#include "source/common/tls/cert_validator/cert_validator.h"
#include "source/common/tls/context_impl.h"
#include "source/common/tls/context_manager_impl.h"
#include "source/common/tls/stats.h"

#include "absl/container/flat_hash_map.h"
#include "absl/synchronization/mutex.h"
#include "openssl/ssl.h"
#include "openssl/x509v3.h"

#ifdef ENVOY_ENABLE_QUIC
#include "quiche/quic/core/crypto/proof_source.h"
#endif

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {

class ClientContextImpl : public ContextImpl,
                          public Envoy::Ssl::ClientContext,
                          public Ssl::TlsCertificateSelectorContext {
public:
  static absl::StatusOr<std::unique_ptr<ClientContextImpl>>
  create(Stats::Scope& scope, const Envoy::Ssl::ClientContextConfig& config,
         Server::Configuration::CommonFactoryContext& factory_context);

  absl::StatusOr<bssl::UniquePtr<SSL>>
  newSsl(const Network::TransportSocketOptionsConstSharedPtr& options,
         Upstream::HostDescriptionConstSharedPtr host) override;

  // Ssl::TlsCertificateSelectorContext
  const std::vector<Ssl::TlsContext>& getTlsContexts() const override { return tls_contexts_; };

  // Ssl::ClientContext
  // Restricted to single-context callers.
  const Ssl::TlsContext& getTlsContext() const override {
    ASSERT(tls_contexts_.size() == 1 && tls_certificate_selector_ == nullptr);
    return tls_contexts_[0];
  }

  int selectTlsContext(SSL*);

protected:
  ClientContextImpl(
      Stats::Scope& scope, const Envoy::Ssl::ClientContextConfig& config,
      const std::vector<std::reference_wrapper<const Ssl::TlsCertificateConfig>>& tls_certificates,
      bool add_selector, Server::Configuration::CommonFactoryContext& factory_context,
      absl::Status& creation_status);

private:
  friend class ClientContextImplPeer;

  struct SessionCacheKey {
    std::string sni;
    std::string endpoint;
  };

  struct SessionCacheEntry;
  using SessionCacheList = std::list<SessionCacheEntry>;
  // Iterators into session_keys_lru_, most recently used first. std::list keeps element
  // iterators valid across splice and container moves, so the positions stored in each entry
  // survive reordering and hash map rehashing.
  using SessionIndexList = std::list<SessionCacheList::iterator>;

  struct SessionCacheEntry {
    SessionCacheKey key;
    bssl::UniquePtr<SSL_SESSION> session;
    // This entry's own nodes in its SNI and endpoint index lists. They let every lookup, use,
    // and eviction unlink or reorder the entry in O(1) instead of searching the index lists.
    SessionIndexList::iterator sni_position;
    SessionIndexList::iterator endpoint_position;
  };

  struct SniSessionBucket {
    SessionIndexList sessions;
    absl::flat_hash_map<std::string, SessionIndexList> sessions_by_endpoint;
  };

  static int sslSessionCacheKeyIndex();

  int newSessionKey(SSL* ssl, SSL_SESSION* session);
  SessionCacheKey sessionCacheKey(const Network::TransportSocketOptionsConstSharedPtr& options,
                                  Upstream::HostDescriptionConstSharedPtr host) const;
  void setSessionForKey(SSL* ssl, const SessionCacheKey& key);
  void insertSession(const SessionCacheKey& key, bssl::UniquePtr<SSL_SESSION> session)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(session_keys_mu_);
  void promoteSession(SessionCacheList::iterator entry)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(session_keys_mu_);
  void eraseSession(SessionCacheList::iterator entry)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(session_keys_mu_);
  void setSessionFromContextCache(SSL* ssl);
  bool scopeUpstreamTlsSessionCacheBySni() const;
  bool scopeUpstreamTlsSessionCacheByEndpoint() const;

  const std::string server_name_indication_;
  const bool auto_host_sni_;
  const bool allow_renegotiation_;

  const size_t max_session_keys_;
  absl::Mutex session_keys_mu_;
  std::deque<bssl::UniquePtr<SSL_SESSION>> session_keys_ ABSL_GUARDED_BY(session_keys_mu_);
  SessionCacheList session_keys_lru_ ABSL_GUARDED_BY(session_keys_mu_);
  absl::flat_hash_map<std::string, SniSessionBucket>
      session_keys_by_sni_ ABSL_GUARDED_BY(session_keys_mu_);
  Ssl::UpstreamTlsCertificateSelectorPtr tls_certificate_selector_;
};

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
