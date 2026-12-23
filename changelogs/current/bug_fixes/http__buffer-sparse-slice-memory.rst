Fixed buffered HTTP/1.1 request bodies costing up to 32x their size in memory when they
arrive in small reads. When buffers are merged, a slice whose data occupies less than a
quarter of its capacity is now copied and packed into the destination buffer instead of
being retained as a mostly-empty slice, so the memory held by a buffered body is bounded
by the size of the body rather than by the number of reads it arrived in. This behavior
can be reverted by setting the runtime guard
``envoy.reloadable_features.buffer_coalesce_sparse_slices`` to ``false``.
