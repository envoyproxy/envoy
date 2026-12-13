Added :ref:`empty_response_hold_time
<envoy_v3_api_field_extensions.clusters.dns.v3.DnsCluster.empty_response_hold_time>` to the DNS
cluster. When set, a strict or logical DNS resolution that completes with no addresses, such as an
NXDOMAIN or a NODATA answer, keeps the hosts of the last resolution that returned addresses until the
hold has passed since that resolution, and the first such resolution after the hold removes them.
