``<cert_name>`` is the :ref:`name <envoy_v3_api_field_extensions.transport_sockets.tls.v3.TlsCertificate.name>`
of the TLS certificate, or the :ref:`name
<envoy_v3_api_field_extensions.transport_sockets.tls.v3.CertificateValidationContext.name>` of the
validation context for CA certificates. If that is not set, it is the name of the SDS secret of the
certificate. A TLS certificate configured inline without a name is named ``unnamed_cert_`` followed
by a hash of its certificate chain, or of its PKCS#12 data. The CA certificates of a validation
context configured inline without a name are named ``unnamed_ca_cert_`` followed by a hash of its
``trusted_ca`` data.

.. csv-table::
   :header: Name, Type, Description
   :widths: 1, 1, 2

   ``expiration_unix_time_seconds``, Gauge, Number of seconds since UNIX epoch of the expiration date of the certificate.

The statistics of a certificate are removed when no TLS context has a certificate with its name
anymore, for example after an update removes the filter chain that has it.
