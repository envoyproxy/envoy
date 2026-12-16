Added :ref:`empty_response_hold_time
<envoy_v3_api_field_extensions.clusters.dns.v3.DnsCluster.empty_response_hold_time>` to the DNS
cluster. When set, a strict or logical DNS endpoint keeps its hosts through resolutions that complete
with no addresses, such as an NXDOMAIN or a NODATA answer from a resolver that reports it as
completed, as c-ares does, until the hold has passed since the first of them. The first such
resolution after that removes the hosts, by the usual host removal rules for strict DNS and at once
for logical DNS, and a resolution that returns addresses ends the hold. Each held resolution counts
``update_empty``. When the field is unset, logical DNS keeps its host through such resolutions and
counts each as a failure. When it is set, logical DNS removes its host after the hold and counts each
such resolution as a success that schedules the next one at the refresh rate. The field takes effect
only when ``envoy.reloadable_features.enable_new_dns_implementation`` is true.
