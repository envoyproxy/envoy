Fixed ``DFPClusterStore`` to store its cluster map per ``Singleton::Manager`` instance (pinned for
the lifetime of the server's ``Singleton::Manager``) instead of in a process-global static. This
prevents multiple Envoy instances in the same process with identically named dynamic forward proxy
clusters (such as ``base`` in Envoy Mobile) from overwriting each other's cluster entries and
failing requests with ``503`` (``dynamic_forward_proxy_cluster_is_gone``) when another instance
shuts down.
