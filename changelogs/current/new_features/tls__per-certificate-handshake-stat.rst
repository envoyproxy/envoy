Added the ``ssl.certificate.<cert_name>.handshake`` counter to the
:ref:`listener certificate statistics <config_listener_stats_certs>`, which counts the full TLS
handshakes in which the listener presented each certificate. With several certificates on a
listener, for example RSA and ECDSA ones, it tells which certificate the handshakes served. Session
resumptions and QUIC (HTTP/3) connections are not counted.
