Fixed a crash when generating a PROXY protocol v2 header for a connection whose source or
destination address is a scoped IPv6 address (for example ``fe80::1%1``). The address bytes
are now read directly from the address object instead of formatting the address to a string
and re-parsing it, which threw on the zone id and terminated the process. Mixed IPv4/IPv6
endpoint pairs are now written as ``AF_INET6`` with the IPv4 endpoint in IPv4-mapped form.
