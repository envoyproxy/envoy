Fixed the cross priority host map keeping a logical host under its first address after the dynamic
forward proxy cluster or a logical DNS cluster changed the host's address in place. Once the dynamic
forward proxy removed such a host, a stateful session or override host lookup of that address could
still pick it, and a new host at that address got no entry. The map now follows the host unless
another host keeps its new address. Workers see the change with the cluster's next host, health or
outlier update, which a logical DNS cluster with a healthy host may not have while that host lives.
Once they do, a strict stateful session or override host pick of the host's previous address no
longer reaches the host.
A removal also no longer evicts an entry that another host at the same address holds.
