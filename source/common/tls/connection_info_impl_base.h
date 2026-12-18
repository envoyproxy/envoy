#pragma once

#include <optional>
#include <string>

#include "envoy/common/optref.h"
#include "envoy/ssl/connection.h"

#include "source/common/common/logger.h"
#include "source/common/tls/utility.h"

#include "openssl/ssl.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {

// An implementation wraps struct SSL in BoringSSL.
class ConnectionInfoImplBase : public Ssl::ConnectionInfo {
public:
  // Ssl::ConnectionInfo
  bool peerCertificatePresented() const override;
  const std::string& sha256PeerCertificateDigest() const override;
  absl::Span<const std::string> sha256PeerCertificateChainDigests() const override;
  const std::string& sha1PeerCertificateDigest() const override;
  absl::Span<const std::string> sha1PeerCertificateChainDigests() const override;
  const std::string& serialNumberPeerCertificate() const override;
  absl::Span<const std::string> serialNumbersPeerCertificates() const override;
  const std::string& issuerPeerCertificate() const override;
  const std::string& sha256PeerCertificateIssuerDigest() const override;
  const std::string& serialNumberPeerCertificateIssuer() const override;
  const std::string& subjectPeerCertificate() const override;
  Ssl::ParsedX509NameOptConstRef parsedSubjectPeerCertificate() const override;
  const std::string& subjectLocalCertificate() const override;
  const std::string& urlEncodedPemEncodedPeerCertificate() const override;
  const std::string& pemEncodedPeerCertificate() const override;
  const std::string& urlEncodedPemEncodedPeerCertificateChain() const override;
  absl::Span<const std::string> pemEncodedPeerCertificateChain() const override;
  absl::Span<const std::string> pemEncodedValidatedPeerCertificateChain() const override;
  bool peerCertificateSanMatches(const Ssl::SanMatcher& matcher) const override;
  absl::Span<const std::string> uriSanPeerCertificate() const override;
  absl::Span<const std::string> uriSanLocalCertificate() const override;
  absl::Span<const std::string> dnsSansPeerCertificate() const override;
  absl::Span<const std::string> dnsSansLocalCertificate() const override;
  absl::Span<const std::string> ipSansPeerCertificate() const override;
  absl::Span<const std::string> ipSansLocalCertificate() const override;
  absl::Span<const std::string> emailSansPeerCertificate() const override;
  absl::Span<const std::string> emailSansLocalCertificate() const override;
  absl::Span<const std::string> othernameSansPeerCertificate() const override;
  absl::Span<const std::string> othernameSansLocalCertificate() const override;
  absl::Span<const std::string> oidsPeerCertificate() const override;
  absl::Span<const std::string> oidsLocalCertificate() const override;
  std::optional<SystemTime> validFromPeerCertificate() const override;
  std::optional<SystemTime> expirationPeerCertificate() const override;
  const std::string& sessionId() const override;
  uint16_t ciphersuiteId() const override;
  absl::string_view ciphersuiteString() const override;
  uint16_t tlsGroupId() const override;
  absl::string_view tlsGroupString() const override;
  const std::string& tlsVersion() const override;
  const std::string& alpn() const override;
  const std::string& sni() const override;

  virtual SSL* ssl() const PURE;

  // Returns the direct issuer cert from the validated chain, or nullptr if unavailable.
  // Subclasses that store the validated chain should override this.
  virtual X509* validatedPeerIssuer() const { return nullptr; }

  // Returns the validated peer certificate chain (leaf first) if the subclass stores one.
  // Subclasses that store the validated chain should override this.
  virtual OptRef<const std::vector<bssl::UniquePtr<X509>>> validatedPeerCertChain() const {
    return std::nullopt;
  }

protected:
  // Returns the peer leaf certificate, or nullptr if not presented. The default implementation
  // uses the X509-based BoringSSL API, which is only usable on connections whose SSL object was
  // created with an X509-capable method (TCP TLS). QUIC connections use the CRYPTO_BUFFER-based
  // method and override this accordingly.
  virtual bssl::UniquePtr<X509> peerCertificate() const;

  // Returns the certificate that this side of the connection presented, or nullptr if there's
  // none. The returned certificate isn't owned by the caller.
  virtual X509* localCertificate() const { return SSL_get_certificate(ssl()); }

  // Returns the full peer certificate chain including the leaf, or nullptr if not presented.
  // This is the list of certificates as presented by the peer, NOT the chain built during
  // validation; see validatedPeerCertChain() for the latter. The returned stack is not owned by
  // the caller and is valid for the lifetime of this object.
  virtual STACK_OF(X509)* peerCertificateChain() const;

private:
  // Enum values should be the name of the calling function, but capitalized.
  enum class CachedValueTag : uint8_t {
    Alpn,
    SessionId,
    Sni,
    TlsVersion,
    UriSanLocalCertificate,
    DnsSansLocalCertificate,
    IpSansLocalCertificate,
    Sha256PeerCertificateDigest,
    Sha256PeerCertificateChainDigests,
    Sha1PeerCertificateDigest,
    Sha1PeerCertificateChainDigests,
    SerialNumberPeerCertificate,
    SerialNumbersPeerCertificates,
    IssuerPeerCertificate,
    Sha256PeerCertificateIssuerDigest,
    SerialNumberPeerCertificateIssuer,
    SubjectPeerCertificate,
    ParsedSubjectPeerCertificate,
    SubjectLocalCertificate,
    EmailSansLocalCertificate,
    OthernameSansLocalCertificate,
    UriSanPeerCertificate,
    EmailSansPeerCertificate,
    OthernameSansPeerCertificate,
    UrlEncodedPemEncodedPeerCertificate,
    PemEncodedPeerCertificate,
    UrlEncodedPemEncodedPeerCertificateChain,
    PemEncodedValidatedPeerCertificateChain,
    PemEncodedPeerCertificateChain,
    PeerCertificateSanMatches,
    DnsSansPeerCertificate,
    IpSansPeerCertificate,
    OidsPeerCertificate,
    OidsLocalCertificate,
  };

  // Retrieve the given tag from the set of cached values, or create the value via the supplied
  // create function and cache it. The returned reference is valid for the lifetime of this object.
  template <typename ValueType>
  const ValueType& getCachedValueOrCreate(CachedValueTag tag,
                                          std::function<ValueType(SSL* ssl)> create) const;

  // For any given instance of this class, most of the accessors are never called, so
  // having fixed space for cached data that isn't used is a waste. Instead, create a lookup
  // table of cached values that are created on demand. Use a node_hash_map so that returned
  // references are not invalidated when additional items are added.
  using CachedValue = absl::variant<std::string, std::vector<std::string>, Ssl::ParsedX509NamePtr,
                                    bssl::UniquePtr<GENERAL_NAMES>>;
  mutable absl::node_hash_map<CachedValueTag, CachedValue> cached_values_;
};

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
