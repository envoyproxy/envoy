The unified delta xDS mux no longer stops receiving all resources of a type, such as all clusters,
when it also asks for some of them by name, such as with on-demand CDS, before the first request
for that type is sent. Envoy now subscribes to ``*`` next to the names, and unsubscribes from ``*``
when the last watch for every resource of a type goes away. If such a watch is added back on the
same stream, Envoy subscribes to ``*`` on its own. The first request on a stream for a type that is
only watched as a whole still has no names, and a type with no watches left no longer sends an
empty first request after a reconnect. ``*`` has been understood by go-control-plane delta servers
since at least v0.12.0. State-of-the-world requests are unchanged, except that a ``*`` named by a
watch is no longer sent. The legacy delta mux, which is used when
``envoy.reloadable_features.unified_mux`` is ``false``, keeps the old behavior. This behavior can
be reverted by setting the runtime guard ``envoy.restart_features.xds_explicit_wildcard_interest``
to ``false`` at startup.
