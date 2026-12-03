Deprecated overriding ``UpstreamLocalAddressSelectorFactory::createLocalAddressSelector`` in a local
address selector factory. Override ``createLocalAddressSelectorWithConfig`` instead, which also
receives the selector's typed config, the server context, the cluster's stats scope and the
cluster's name. The deprecated method now defaults to returning an error.
