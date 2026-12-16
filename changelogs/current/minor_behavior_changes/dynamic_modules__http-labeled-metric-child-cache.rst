The dynamic modules HTTP filter now keeps, per worker thread and per filter config, the labeled
counter, gauge and histogram children it has resolved, up to 1024 of them, so a module that records a
labeled metric with a label value tuple it recorded before no longer rebuilds the tagged stat name.
A tuple the cache cannot hold resolves through the stats store as before.
