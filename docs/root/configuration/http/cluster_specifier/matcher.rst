.. _config_http_cluster_specifier_matcher:

Matcher cluster specifier
=========================


Overview
--------

The HTTP Matcher cluster specifier allows using a matcher tree to choose router cluster.

When route ``validate_clusters`` is enabled (the default for static inline route configurations),
Envoy validates all cluster names referenced by ``ClusterAction`` nodes at configuration load
time. When ``refreshRouteCluster()`` re-evaluates the matcher (for example, after a filter
updates request attributes or during ``refresh_cluster_on_retry``) and no branch matches, any
previously selected cluster name is cleared.

Configuration
-------------

* This filter should be configured with the type URL ``type.googleapis.com/envoy.extensions.router.cluster_specifiers.Matcher.v3.MatcherClusterSpecifier``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.router.cluster_specifiers.matcher.v3.MatcherClusterSpecifier>`
