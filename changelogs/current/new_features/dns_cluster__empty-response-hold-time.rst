Added :ref:`empty_response_hold_time
<envoy_v3_api_field_extensions.clusters.dns.v3.DnsCluster.empty_response_hold_time>` to the DNS
cluster. When set, a strict or logical DNS resolution that completes with no addresses, such as an
NXDOMAIN or a NODATA answer from a resolver that reports it as completed, as c-ares does, keeps the
hosts of the last resolution that returned addresses until the hold has passed since that
resolution, and the first such resolution after the hold removes them by the usual host removal
rules. Each held resolution counts ``update_empty``. When the field is unset, logical DNS keeps its
host through such resolutions and counts each as a failure. When it is set, logical DNS removes its
host after the hold and counts each such resolution as a success that schedules the next one at the
refresh rate.
