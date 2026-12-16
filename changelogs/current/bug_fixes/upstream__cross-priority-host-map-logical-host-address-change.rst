Fixed the cross priority host map to move a logical host's entry to its new address when the dynamic
forward proxy cluster or a logical DNS cluster changes the host's address in place. Workers see the
moved entry with the next host update of the cluster. Previously the host kept its first address in
the map, so once it was removed a stateful session or an override host lookup of that address could
still pick it, and a new host at that address got no entry. A removal also no longer evicts an entry
that another host at the same address holds.
