The contrib Golang upstream HTTP TCP bridge, ``envoy.upstreams.http.tcp.golang``, now closes its
upstream connection when a request ends, unless the connection has already closed, rather than
returning it to the TCP connection pool. Only the plugin knows where its protocol's exchange ends,
so the next request to that host on the same worker could get a connection the plugin had
half-closed, or bytes the upstream sent after the earlier response ended, which it read as its own
reply. Each request now opens an upstream connection of its own, so the cluster's
``upstream_cx_total`` and ``upstream_cx_destroy_local`` counters grow with its request rate. When data
the plugin sent is still queued, the bridge first keeps the connection out of the pool until that data
is written, for as long as each write makes progress within one second, and otherwise resets the
connection. A reset of the request also resets the upstream connection instead of closing it with a
FIN.
