Fixed buffer merges retaining up to 32x the data size in memory when small reads are
moved into a non-empty buffer, as happens for buffered HTTP/1.1 request bodies. A
read-sized slice whose data occupies less than a quarter of its capacity is now copied
and packed into the destination buffer instead of being retained as a mostly-empty
slice, so the worst-case retained capacity for such slices is now ~4x the data size
(down from ~32x) when the destination's last slice has room for the data; without
room, a sparse slice is still retained whole. This behavior can be reverted by
setting the runtime guard ``envoy.reloadable_features.buffer_coalesce_sparse_slices`` to ``false``.
