Fixed ``local_cluster_rate_limit`` not splitting the limit across replicas when a stats matcher
excludes the ``cluster.<local cluster>.membership_total`` gauge. The share is now computed from the
hosts of the local cluster instead of reading that stat, so it no longer depends on the stats
configuration.
