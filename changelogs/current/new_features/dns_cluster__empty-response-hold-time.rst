Added :ref:`empty_response_hold_time
<envoy_v3_api_field_extensions.clusters.dns.v3.DnsCluster.empty_response_hold_time>` to the DNS
cluster. When set, a strict DNS endpoint keeps its hosts through resolutions that complete with no
addresses, such as an NXDOMAIN or a NODATA answer from a resolver that reports it as completed, as
c-ares does, until the hold has passed since the first of them. The first such resolution after
that removes the hosts by the usual host removal rules, and a resolution that returns addresses ends
the hold. Each held resolution counts ``update_empty``. The field takes effect only for strict DNS,
and only when ``envoy.reloadable_features.enable_new_dns_implementation`` is true.
