Fixed the cross priority host map to move a logical host's entry to its new address when the dynamic
forward proxy cluster or a logical DNS cluster changes the host's address in place. Previously the
host kept its first address in the map, so once the dynamic forward proxy removed it a stateful
session or an override host lookup of that address could still pick it, and a new host at that
address got no entry. The move publishes no host update, so workers see it with the next host,
health or outlier update of the cluster, after which a lookup of the host's previous address no
longer finds it and a lookup of its current address does, unless another host already holds that
address, in which case the moved host has no entry until the dynamic forward proxy removes it and
adds its hostname again. A logical DNS cluster whose host stays healthy may publish no such update
while its host lives. A removal also no longer evicts an entry that another host at the same address
holds.
