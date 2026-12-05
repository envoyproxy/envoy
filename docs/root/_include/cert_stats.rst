.. csv-table::
   :header: Name, Type, Description
   :widths: 1, 1, 2

   ``expiration_unix_time_seconds``, Gauge, Number of seconds since UNIX epoch of the expiration date of the certificate.
   ``selected``, Counter, "Total times a listener selected the certificate for a connection, including QUIC (HTTP/3) connections. Session resumptions, which present no certificate, and handshakes that fail after the selection are also counted."
