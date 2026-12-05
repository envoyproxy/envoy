.. csv-table::
   :header: Name, Type, Description
   :widths: 1, 1, 2

   ``expiration_unix_time_seconds``, Gauge, Number of seconds since UNIX epoch of the expiration date of the certificate.
   ``handshake``, Counter, Total successful full TLS handshakes in which a listener presented the certificate. Session resumptions and QUIC (HTTP/3) connections are not counted.
