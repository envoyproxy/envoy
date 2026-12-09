Added :ref:`onboarding <envoy_v3_api_field_extensions.filters.network.reverse_tunnel.v3.ReverseTunnel.onboarding>`
to the reverse tunnel filter, work in progress. A listener that sets it moves each HTTP/2 tunnel into a
reverse connection cluster's pool at the first ``RPING`` echo that answers the responder's ``RPING``, after
which the cluster's HTTP/2 keepalive checks the tunnel and ``RPING`` stops, while each node keeps
``min_idle_per_worker`` tunnels parked per worker. Onboarding logs ``socket_handoff`` with a ``handoff_kind``
of ``onboarded`` and records no ``cx_upgrade_time``. The cluster's
:ref:`onboarding <envoy_v3_api_field_extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig.onboarding>`
opt-in is no longer hidden. See :ref:`onboarding <config_reverse_tunnel_onboarding>`.
