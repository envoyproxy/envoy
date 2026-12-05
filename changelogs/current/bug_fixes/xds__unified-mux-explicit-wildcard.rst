Fixed a bug in the unified delta xDS mux where Envoy could stop receiving all resources of a type,
such as all clusters, when it also asked for some of them by name, such as with on-demand CDS.
Envoy now keeps the wildcard by subscribing to ``*`` next to the names, and unsubscribes from ``*``
when the last watch for every resource of a type goes away. The first request on a stream for a
type that is only watched as a whole still has no names. ``*`` has been understood by
go-control-plane delta servers since at least v0.12.0. State-of-the-world requests are unchanged.
This behavior can be reverted by setting the runtime guard
``envoy.restart_features.xds_explicit_wildcard_interest`` to ``false`` at startup.
