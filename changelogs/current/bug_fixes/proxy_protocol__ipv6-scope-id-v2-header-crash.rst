Fixed Envoy exiting when generating a PROXY protocol v2 header for an IPv6 address with a scope id,
such as ``fe80::1%2``. The v2 header is now built from the address bytes held by the address
objects instead of formatting them to a string and parsing them again. When the source and
destination addresses have different IP versions, the v2 header now uses the IPv6 address family
and writes the IPv4 address as an IPv4-mapped IPv6 address (``::ffff:a.b.c.d``).
