Added the ``ssl.certificate.<cert_name>.selected`` counter to the
:ref:`listener certificate statistics <config_listener_stats_certs>`, which counts the times a
listener selected each certificate for a connection, including QUIC (HTTP/3) connections. With
several certificates on a listener, for example RSA and ECDSA ones, it tells which certificate the
connections used. Session resumptions and handshakes that fail after the selection are also counted.
