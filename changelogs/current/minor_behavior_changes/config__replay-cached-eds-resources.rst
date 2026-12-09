Extended the cached resource replay added for SDS to ``ClusterLoadAssignment`` over ADS. When a new
EDS watch is added for an assignment name that another watch on the same delta gRPC mux (or SotW
gRPC mux with ``envoy.reloadable_features.unified_mux`` enabled) already subscribes to, and the new
watch has not received any update yet, Envoy now delivers the assignment from the existing EDS
resources cache instead of waiting for the management server to send it again. This is the case of
a cluster re-created by a CDS update that did not change its ``eds_service_name``: previously the
new cluster stayed warming until its ``initial_fetch_timeout`` expired or the server pushed the
assignment again. Because the assignment now arrives through a regular ``onConfigUpdate()``, the
``assignment_use_cached`` counter no longer increments in this scenario, and the
``endpoint_stale_after`` timer restarts from the replay. This behavior can be temporarily reverted
by setting the runtime flag ``envoy.reloadable_features.xds_replay_cached_eds_resources`` to
``false``. Setting ``envoy.reloadable_features.xds_replay_cached_resources`` to ``false`` disables
replay for both SDS and EDS.
