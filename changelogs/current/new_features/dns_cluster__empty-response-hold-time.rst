Added :ref:`empty_response_hold_time
<envoy_v3_api_field_extensions.clusters.dns.v3.DnsCluster.empty_response_hold_time>` to the DNS
cluster. When set, a strict or logical DNS resolution that completes with no addresses, such as an
NXDOMAIN or a NODATA answer from a resolver that reports it as completed, as c-ares does, keeps the
hosts of the last resolution that returned addresses until the hold has passed since that
resolution, and the first such resolution after the hold removes them. Logical DNS keeps its host
through such resolutions when the field is unset, so for logical DNS the field bounds how long it
does, and with the field set it counts such a resolution as a success at the refresh rate.
