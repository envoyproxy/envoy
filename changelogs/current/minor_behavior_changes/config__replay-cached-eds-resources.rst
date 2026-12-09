Extended the cached resource replay added for SDS to ``ClusterLoadAssignment``. When a new EDS
watch is added for an assignment name that another watch on the same delta gRPC mux (or SotW gRPC
mux with ``envoy.reloadable_features.unified_mux`` enabled) already subscribes to, and the new
watch has not received any update yet, Envoy now delivers the last received version of that
assignment to the new watch instead of waiting for the management server to send it again. This is
the case of a cluster re-created by a CDS update that did not change its ``eds_service_name``:
previously the new cluster stayed warming until its ``initial_fetch_timeout`` expired or the server
pushed the assignment again. Because the assignment now arrives through a regular
``onConfigUpdate()``, the ``assignment_use_cached`` counter no longer increments in this scenario.
This behavior can be temporarily reverted by setting the runtime flag
``envoy.reloadable_features.xds_replay_cached_eds_resources`` to ``false``, which also stops the
assignments from being cached for replay; the flag is read when the mux creates its watch map for
the type, so it must be set in the bootstrap static runtime layer. Setting
``envoy.reloadable_features.xds_replay_cached_resources`` to ``false`` disables replay for both SDS
and EDS.
