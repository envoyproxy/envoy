.. _arch_overview_ssl:

TLS
===

Envoy can terminate TLS from downstream clients, and originate TLS to upstream servers:

Terminating TLS
    A :ref:`DownstreamTlsContext <envoy_v3_api_msg_extensions.transport_sockets.tls.v3.DownstreamTlsContext>`
    in the :ref:`transport socket <envoy_v3_api_field_config.listener.v3.FilterChain.transport_socket>`
    of a listener's filter chain.
Originating TLS
    An :ref:`UpstreamTlsContext <envoy_v3_api_msg_extensions.transport_sockets.tls.v3.UpstreamTlsContext>`
    in the :ref:`transport socket <envoy_v3_api_field_config.cluster.v3.Cluster.transport_socket>`
    of a cluster.

Both have a :ref:`CommonTlsContext <envoy_v3_api_msg_extensions.transport_sockets.tls.v3.CommonTlsContext>`,
with:

Certificates
    The certificates that Envoy presents. A downstream context can have several, and Envoy
    :ref:`selects one <arch_overview_ssl_cert_select>` for each connection. An upstream context
    can have one, which it presents as a client certificate, for mutual TLS (or, with a certificate
    selector, :ref:`several <arch_overview_ssl_cert_select>`). Without one, Envoy only verifies the
    server.
Verification
    How Envoy verifies the peer's certificate: its chain to trusted CAs, its subject alternative
    names (SANs), hashes of the certificate or its public key, and certificate revocation lists.
    It is :ref:`not enabled by default <arch_overview_ssl_enabling_verification>`.
Parameters
    The :ref:`TLS versions, cipher suites, groups and signature algorithms
    <envoy_v3_api_msg_extensions.transport_sockets.tls.v3.TlsParameters>`. By default, TLS 1.2
    and 1.3.
ALPN
    The :ref:`protocols <envoy_v3_api_field_extensions.transport_sockets.tls.v3.CommonTlsContext.alpn_protocols>`
    offered or accepted. The HTTP connection manager uses the negotiated protocol to choose between
    HTTP/1.1 and HTTP/2.

Also:

SNI
    Downstream, the SNI selects the :ref:`filter chain
    <envoy_v3_api_field_config.listener.v3.FilterChainMatch.server_names>` and the certificate.
    Upstream, Envoy sends the :ref:`configured SNI
    <envoy_v3_api_field_extensions.transport_sockets.tls.v3.UpstreamTlsContext.sni>`, or with
    :ref:`auto_host_sni <envoy_v3_api_field_extensions.transport_sockets.tls.v3.UpstreamTlsContext.auto_host_sni>`,
    the upstream host's name.
Session resumption
    Downstream, Envoy issues session tickets (`RFC 5077 <https://www.ietf.org/rfc/rfc5077.txt>`_).
    With :ref:`configured keys <envoy_v3_api_field_extensions.transport_sockets.tls.v3.DownstreamTlsContext.session_ticket_keys>`,
    sessions can be resumed across hot restarts and on other Envoy instances; without them, only on
    the same instance. For TLS 1.2, it also keeps a session cache. Upstream, Envoy keeps
    :ref:`session keys <envoy_v3_api_field_extensions.transport_sockets.tls.v3.UpstreamTlsContext.max_session_keys>`
    (one by default) to resume sessions.
Secrets from SDS
    Certificates, trusted CAs and session ticket keys can be :ref:`fetched and rotated
    <arch_overview_ssl_sds>` with SDS.
OCSP stapling
    Downstream, Envoy can :ref:`staple OCSP responses <arch_overview_ssl_ocsp_stapling>` to its
    certificates.
Private key providers
    Private key operations (signing and decrypting) can be done asynchronously by :ref:`an extension
    <envoy_v3_api_msg_extensions.transport_sockets.tls.v3.PrivateKeyProvider>`, for keys in
    hardware such as a TPM, or for TLS acceleration. They use the `BoringSSL private key method
    interface <https://github.com/google/boringssl/blob/c0b4c72b6d4c6f4828a373ec454bd646390017d4/include/openssl/ssl.h#L1169>`_.
Extensions
    :ref:`Certificate validators <arch_overview_ssl_custom_validator>`, :ref:`certificate selectors
    <envoy_v3_api_field_extensions.transport_sockets.tls.v3.CommonTlsContext.custom_tls_certificate_selector>`
    and :ref:`handshakers <arch_overview_ssl_custom_handshaker>`.

TLS stats are listed for :ref:`listeners <config_listener_stats_tls>` and :ref:`clusters
<config_cluster_manager_cluster_stats_tls>`. :ref:`Errors <arch_overview_ssl_trouble_shooting>`
can be written to access logs.

TLS libraries
-------------

Envoy uses `BoringSSL <https://boringssl.googlesource.com/boringssl>`_ by default.

It can be built with `OpenSSL <https://openssl.org>`_ instead, with the ``--config=openssl`` Bazel
option. OpenSSL (3.5 or later) is not linked into Envoy: it is loaded at runtime. HTTP/3 is not
available, and OpenSSL builds are not covered by the :repo:`Envoy security policy <SECURITY.md>`.

See :repo:`bazel/SSL.md` for the build options.

.. _arch_overview_ssl_fips:

FIPS
^^^^

BoringSSL can be built in its
`FIPS mode <https://boringssl.googlesource.com/boringssl/+/main/crypto/fipsmodule/FIPS.md>`_, with
the ``--config=boringssl-fips`` Bazel option. The Envoy project supports and tests this build on
Linux x86_64. Its :option:`--version` output shows ``BoringSSL-FIPS``. In FIPS mode, the default
cipher suites and groups are FIPS approved ones.

OpenSSL builds use FIPS mode if OpenSSL, or the operating system, is configured for it.

A FIPS module is needed for FIPS compliance, but is not enough by itself. You may also need, for
example, to use only approved algorithms, or only private keys generated by a module in FIPS mode.
See the security policy of the module, or an `accredited CMVP laboratory
<https://csrc.nist.gov/projects/testing-laboratories>`_.

.. _arch_overview_ssl_pqc:

Post-quantum key exchange
^^^^^^^^^^^^^^^^^^^^^^^^^

With BoringSSL, the default groups of both downstream and upstream contexts start with
**X25519MLKEM768**: a hybrid of X25519 and the post-quantum ML-KEM-768. It protects against
"harvest now, decrypt later" attacks by quantum computers. Peers that do not support it fall back
to X25519, P-256 or P-384 (P-256 or P-384 in FIPS mode).

It adds about 1 KB to the ``ClientHello`` and ``ServerHello``, which can add packets to the
handshake.

To turn it off, set the runtime flag ``envoy.reloadable_features.pqc_default_ecdh_curves`` to
``false``, or set the :ref:`ecdh_curves
<envoy_v3_api_field_extensions.transport_sockets.tls.v3.TlsParameters.ecdh_curves>`. For example:

.. yamlinclude:: _include/ssl-pqc.yaml
   :path:
      static_resources.listeners[name=listener_0]
      filter_chains[0]
      transport_socket
   :emphasize: typed_config.common_tls_context.tls_params.ecdh_curves

.. _arch_overview_ssl_enabling_verification:

Enabling certificate verification
---------------------------------

Envoy does not verify the peer's certificate unless the :ref:`validation context
<envoy_v3_api_msg_extensions.transport_sockets.tls.v3.CertificateValidationContext>` says how:

:ref:`trusted_ca <envoy_v3_api_field_extensions.transport_sockets.tls.v3.CertificateValidationContext.trusted_ca>`
    Verifies that the certificate chains to one of these CAs. It does not check whose certificate
    it is: for that, add SAN matching.
:ref:`match_typed_subject_alt_names <envoy_v3_api_field_extensions.transport_sockets.tls.v3.CertificateValidationContext.match_typed_subject_alt_names>`
    Verifies that the certificate has a matching SAN. Upstream,
    :ref:`auto_sni_san_validation <envoy_v3_api_field_extensions.transport_sockets.tls.v3.UpstreamTlsContext.auto_sni_san_validation>`
    matches the SNI sent instead.
:ref:`verify_certificate_hash <envoy_v3_api_field_extensions.transport_sockets.tls.v3.CertificateValidationContext.verify_certificate_hash>`, :ref:`verify_certificate_spki <envoy_v3_api_field_extensions.transport_sockets.tls.v3.CertificateValidationContext.verify_certificate_spki>`
    Pins the certificate, or its public key, by hash.
:ref:`crl <envoy_v3_api_field_extensions.transport_sockets.tls.v3.CertificateValidationContext.crl>`
    Rejects revoked certificates.

SAN matching and CRLs need ``trusted_ca``: without it, the configuration is rejected. Only the
hash pins can be used without it.

Downstream, with only ``trusted_ca``, Envoy asks clients for a certificate, but accepts connections
without one, unless
:ref:`require_client_certificate <envoy_v3_api_field_extensions.transport_sockets.tls.v3.DownstreamTlsContext.require_client_certificate>`
is set. With SAN matching or pins, it requires one.

For example, a listener that verifies client certificates against a CA, and a cluster that
verifies the upstream's certificate against the system CAs, and that it is for ``foo``, as cURL
would:

.. yamlinclude:: _include/ssl.yaml
    :path: static_resources
    :emphasize:
       listeners[name=listener_0].filter_chains[0].transport_socket
       clusters[name=some_service].transport_socket

``/etc/ssl/certs/ca-certificates.crt`` is the system CA bundle on Debian. Elsewhere, it is usually
one of:

* ``/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem`` (CentOS/RHEL 7)
* ``/etc/pki/tls/certs/ca-bundle.crt`` (Fedora/RHEL 6)
* ``/etc/ssl/ca-bundle.pem`` (OpenSUSE)
* ``/usr/local/etc/ssl/cert.pem`` (FreeBSD)
* ``/etc/ssl/cert.pem`` (OpenBSD)

.. _arch_overview_ssl_custom_validator:

Custom certificate validators
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

The options above are those of the default validator. A :ref:`custom validator
<envoy_v3_api_field_extensions.transport_sockets.tls.v3.CertificateValidationContext.custom_validator_config>`
(in the ``envoy.tls.cert_validator`` extension category) can replace it: for example, to verify
`SPIFFE <https://github.com/spiffe/spiffe>`_ certificates, with a trust bundle for each trust
domain.

.. _arch_overview_ssl_cert_select:

Certificate selection
---------------------

A downstream context can have several certificates, with keys of different types and sizes, such as
RSA and ECDSA (P-256, P-384 or P-521), for different server names. A :ref:`certificate selector
<envoy_v3_api_field_extensions.transport_sockets.tls.v3.CommonTlsContext.custom_tls_certificate_selector>`
can replace the default selection, described here.

The server names of a certificate are its DNS SANs, or if it has no SANs, its subject common name.
A wildcard name, such as ``*.example.com``, matches one label: ``test.example.com``, but not
``a.test.example.com``. If several certificates of the same key type have the same name, the first
is used for it. Static and SDS certificates cannot be mixed in one context.

For each connection, Envoy looks for a certificate:

1. That exactly matches the SNI.
2. If there is none, that matches the SNI with a wildcard.
3. If there is no SNI, or (with :ref:`full_scan_certs_on_sni_mismatch
   <envoy_v3_api_field_extensions.transport_sockets.tls.v3.DownstreamTlsContext.full_scan_certs_on_sni_mismatch>`)
   no certificate matched it, of all of the certificates.

At each step, a certificate is chosen if it suits the client's key type, and its :ref:`OCSP
<arch_overview_ssl_ocsp_stapling>` response suits the staple policy. Clients that support ECDSA
get an ECDSA certificate with a curve they support, or if there is none, an RSA certificate.

If no certificate suits, Envoy uses the first certificate. This may fail the handshake, for
example for a client that only supports RSA, when the certificate is ECDSA. If the client asked
for an OCSP staple, and the certificate fails the OCSP policy, the connection is refused.

.. note::

  ``full_scan_certs_on_sni_mismatch`` is off by default: a full scan for each connection is O(n) in
  the number of certificates, which a client could use for denial of service.

An upstream context can have only one certificate, unless it has a certificate selector, and
:ref:`max_session_keys <envoy_v3_api_field_extensions.transport_sockets.tls.v3.UpstreamTlsContext.max_session_keys>`
is ``0``, which turns off session resumption.

Key preference
^^^^^^^^^^^^^^

When the runtime guard ``envoy.reloadable_features.tls_certificate_key_preference`` is set to ``true``, certificates
are selected by the type and size of their keys, rather than only preferring ECDSA over RSA:

* A name or name pattern can have a certificate for each key type and size. If multiple certificates with the same key
  type and size (for example RSA 2048 or ECDSA P-256) are specified for the same name or name pattern, the first one
  loaded is used for that name.
* Of the certificates for a name that adhere to the OCSP policy and have a key that the client supports, the one with
  the most preferred key is selected. If the client supports none of the certificates for the exact or the wildcard
  name, the most preferred certificate for the exact name, or else the wildcard name, that adheres to the OCSP policy
  and is not ECDSA is selected, since the client's support for keys other than ECDSA is only inferred from the
  ClientHello. Otherwise selection continues with the full scan or the first certificate, as described above. The full
  scan also selects the certificate with the most preferred key.
* The keys are preferred in this order:

  * ECDSA with P-521, then P-384.
  * RSA with 3072-bit or larger keys, larger keys first.
  * ECDSA with P-256.
  * Any other key type, such as Ed25519.
  * RSA with smaller keys, larger keys first.

  Certificates with the same key type and size are preferred in the order they are loaded.
* The client supports an ECDSA key if it supports its curve. A client that uses TLS 1.3 supports an RSA key or a key of
  another type if it offers a TLS 1.3 signature algorithm for it, for example ``rsa_pss_rsae_sha256`` for RSA. A client
  that does not use TLS 1.3 supports an RSA key if it offers an RSA cipher suite that the listener enables, and an RSA
  signature algorithm or no ``signature_algorithms`` extension. It supports no key type other than ECDSA and RSA.
* For QUIC, which has no access to the ClientHello yet, the client is assumed to support RSA and the curves that QUIC
  supports, but no key type other than ECDSA and RSA.

.. _arch_overview_ssl_sds:

Secret discovery service (SDS)
------------------------------

Certificates, keys and trusted CAs can be in the configuration, or be SDS secrets, fetched from an
:ref:`SDS <config_secret_discovery_service>` server, or from :ref:`files that Envoy watches
<xds_certificate_rotation>`. SDS secrets are rotated when they change. Secrets in the
configuration, including those read from files it names, are only reloaded with the
configuration.

.. _arch_overview_ssl_ocsp_stapling:

OCSP stapling
-------------

A downstream context can staple an Online Certificate Status Protocol (OCSP) response to each of
its certificates, from the certificate's :ref:`ocsp_staple
<envoy_v3_api_field_extensions.transport_sockets.tls.v3.TlsCertificate.ocsp_staple>`. The response
must be for that certificate, and say that it has not been revoked.

Envoy staples it for clients that ask for it, with the ``status_request`` extension. The
:ref:`staple policy <envoy_v3_api_field_extensions.transport_sockets.tls.v3.DownstreamTlsContext.ocsp_staple_policy>`
says what Envoy does when the response is missing or expired:

:ref:`LENIENT_STAPLING <envoy_v3_api_enum_value_extensions.transport_sockets.tls.v3.DownstreamTlsContext.OcspStaplePolicy.LENIENT_STAPLING>` (the default)
    Uses the certificate without a staple.
:ref:`STRICT_STAPLING <envoy_v3_api_enum_value_extensions.transport_sockets.tls.v3.DownstreamTlsContext.OcspStaplePolicy.STRICT_STAPLING>`
    Uses the certificate without a staple if the response is missing, but not if it has expired.
:ref:`MUST_STAPLE <envoy_v3_api_enum_value_extensions.transport_sockets.tls.v3.DownstreamTlsContext.OcspStaplePolicy.MUST_STAPLE>`
    A missing response is a configuration error. An expired one stops the certificate being used.

`Must-staple <https://tools.ietf.org/html/rfc7633>`_ certificates always use ``MUST_STAPLE``.

Upstream contexts ignore OCSP responses.

.. _arch_overview_ssl_auth_filter:

Authentication filter
---------------------

The :ref:`client TLS authentication filter <config_network_filters_client_ssl_auth>` allows
connections whose client certificate hash is in a list of principals, fetched from a REST
service, or whose address is in an IP allowlist. It can be used to build VPN-like access to web
services at the edge.

.. _arch_overview_ssl_custom_handshaker:

Custom handshaker extension
---------------------------

A :ref:`custom handshaker <envoy_v3_api_field_extensions.transport_sockets.tls.v3.CommonTlsContext.custom_handshaker>`
can replace the TLS handshake, for behavior that is hard to express with callbacks. It is not
needed to use private key providers.

A custom handshaker can extend :repo:`SslHandshakerImpl <source/common/tls/ssl_handshaker.h>`, to
reuse its implementation of :repo:`Ssl::ConnectionInfo <envoy/ssl/connection.h>`. It declares
which TLS features it handles in its :repo:`HandshakerCapabilities <envoy/ssl/handshaker.h>`, and
the default handshaker handles the rest.

``SslHandshakerImplForTest``, in :repo:`test/common/tls/handshaker_test.cc`, is an example, with
special-case ``SSL_ERROR`` handling and callbacks.

.. _arch_overview_ssl_trouble_shooting:

Troubleshooting
---------------

TLS errors are in access logs:

Upstream
    :ref:`UPSTREAM_TRANSPORT_FAILURE_REASON <config_access_log_format_upstream_transport_failure_reason>`,
    or :ref:`upstream_transport_failure_reason <envoy_v3_api_field_data.accesslog.v3.AccessLogCommon.upstream_transport_failure_reason>`
    for gRPC access logs.
Downstream
    :ref:`DOWNSTREAM_TRANSPORT_FAILURE_REASON <config_access_log_format_downstream_transport_failure_reason>`,
    or :ref:`downstream_transport_failure_reason <envoy_v3_api_field_data.accesslog.v3.AccessLogCommon.downstream_transport_failure_reason>`
    for gRPC access logs, in listener access logs.

Common errors are below. Most of the ``ALERT`` errors are alerts from the peer, about Envoy's
certificate or configuration.

``Secret is not supplied by SDS``
    Envoy is waiting for SDS to send the certificate, key or trusted CA.
``SSLV3_ALERT_CERTIFICATE_EXPIRED``
    The certificate has expired.
``SSLV3_ALERT_CERTIFICATE_UNKNOWN``
    The certificate was not accepted, for example because its SANs did not match. Envoy sends this
    alert when it rejects a certificate.
``TLSV1_ALERT_BAD_CERTIFICATE_HASH_VALUE``
    The certificate does not match the configured hashes. Envoy sends this alert when a
    certificate fails ``verify_certificate_hash`` or ``verify_certificate_spki``.
``SSLV3_ALERT_HANDSHAKE_FAILURE``
    The handshake failed, often because the upstream requires a client certificate, and none was
    sent.
``TLSV1_ALERT_PROTOCOL_VERSION``
    The peers have no TLS version in common.
``TLSV1_ALERT_UNKNOWN_CA``
    The peer does not trust the CA of the certificate.

See the `BoringSSL errors <https://github.com/google/boringssl/blob/main/crypto/err/ssl.errordata>`_
for others.
