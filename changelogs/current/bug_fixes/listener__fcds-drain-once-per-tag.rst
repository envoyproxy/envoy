Fixed the Filter Chain Discovery Service (FCDS) draining a replaced or removed filter chain once for
every live version of a listener updated in place, instead of once per listener. Each extra drain
raised the ``listener_manager.total_filter_chains_draining`` gauge and armed another
drain timer for the same connections.
