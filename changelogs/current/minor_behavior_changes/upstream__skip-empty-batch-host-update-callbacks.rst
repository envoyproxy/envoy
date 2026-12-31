``PrioritySetImpl::batchHostUpdate()`` now skips firing member update callbacks when no
per-priority host updates occur during the batch, avoiding spurious thread-aware load balancer
rebuilds (such as RingHash and Maglev) on unchanged EDS pushes. Clusters configured with
``close_connections_on_host_set_change`` will no longer drain connections on unchanged EDS pushes.
This behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.skip_empty_batch_host_update_callbacks`` to ``false``.
