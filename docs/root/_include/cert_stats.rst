``<cert_name>`` is the name of the SDS secret of the certificate. A TLS certificate configured
inline is named ``unnamed_cert_`` followed by a hash of the path of its file, the name of its
environment variable, or its inline data.

.. csv-table::
   :header: Name, Type, Description
   :widths: 1, 1, 2

   ``expiration_unix_time_seconds``, Gauge, Number of seconds since UNIX epoch of the expiration date of the certificate.
