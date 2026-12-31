Fixed the dynamic module cluster leaving a request waiting for its timeout when the load balancer
that was resolving its async host selection was destroyed, for example when CDS replaces the
cluster. Each selection still in flight now fails with no host, so the request gets a ``503`` right
away, and a module result that arrives after the load balancer is gone is dropped.
