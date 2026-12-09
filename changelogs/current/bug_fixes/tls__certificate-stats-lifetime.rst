The per-certificate statistics of TLS contexts, ``ssl.certificate.<cert_name>.*``, including those
of CA certificates, are now removed with the TLS context, for example when an in-place listener
update replaces a filter chain. Previously they lasted as long as the listener or cluster, so the
statistics of certificates that were no longer configured were kept. A TLS context that replaces
another one with the same certificate names, as on an SDS update, keeps their values. This behavior
can be reverted by setting runtime guard ``envoy.reloadable_features.tls_certificate_stats_scope``
to ``false``.
