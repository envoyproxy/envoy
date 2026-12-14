The reverse connection cluster now adds every host it creates within one main thread pass in a
single host set update, instead of one update per new host, so ``membership_change`` counts once
per update. Its cleanup now keeps a host for one more cleanup interval after a load balancer last
chose it, as the original destination cluster does, so a host that no connection pool holds is
removed within two cleanup intervals of its last selection.
