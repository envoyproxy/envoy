The :ref:`RBAC network filter <config_network_filters_rbac>` now enforces its policies on QUIC connections,
which it previously allowed unchecked, and rejects
:ref:`delay_deny <envoy_v3_api_field_extensions.filters.network.rbac.v3.RBAC.delay_deny>` on QUIC listeners.
This behavior can be reverted by setting ``envoy.reloadable_features.network_rbac_enforce_on_quic`` to ``false``.
