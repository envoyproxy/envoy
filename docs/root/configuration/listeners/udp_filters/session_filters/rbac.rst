.. _config_udp_session_filters_rbac:

Role Based Access Control (RBAC)
================================

The RBAC session filter authorizes UDP sessions by their addresses, using the same policy language
as the :ref:`network RBAC filter <config_network_filters_rbac>`. The policy is evaluated once, when
the UDP proxy creates a session for a new sender. If the session is denied, no upstream is created
and later datagrams of the session are dropped.

A denied session stays in the UDP proxy until it is idle for the proxy's
:ref:`idle_timeout <envoy_v3_api_field_extensions.filters.udp.udp_proxy.v3.UdpProxyConfig.idle_timeout>`.

Shadow rules are evaluated alongside the enforced rules, and only record their result in stats and
dynamic metadata.

* This filter should be configured with the type URL ``type.googleapis.com/envoy.extensions.filters.udp.udp_proxy.session.rbac.v3.RBAC``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.filters.udp.udp_proxy.session.rbac.v3.RBAC>`

.. note::

  Session filters don't run when
  :ref:`use_per_packet_load_balancing <envoy_v3_api_field_extensions.filters.udp.udp_proxy.v3.UdpProxyConfig.use_per_packet_load_balancing>`
  is set.

Example
-------

.. code-block:: yaml

  session_filters:
  - name: envoy.filters.udp.session.rbac
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.udp.udp_proxy.session.rbac.v3.RBAC
      stat_prefix: dns
      rules:
        action: ALLOW
        policies:
          internal-clients:
            permissions:
            - any: true
            principals:
            - remote_ip:
                address_prefix: 10.0.0.0
                prefix_len: 8

Supported checks
----------------

A UDP session has no connection, TLS session, HTTP headers or selected upstream host when the
policy is evaluated. Config that uses a check needing any of these is rejected at load time,
because a check that can never match could allow traffic when it is used in a deny rule or inside
a ``not``.

.. csv-table::
  :header: Format, Supported, Rejected
  :widths: 1, 2, 2

  ``rules``, "``any``, ``remote_ip``, ``direct_remote_ip``, ``destination_ip``, ``destination_port``, ``destination_port_range``, ``metadata``, ``filter_state``, ``sourced_metadata`` with dynamic metadata, ``and``/``or``/``not`` of these, and extensions that declare they need none of the data above", "``header``, ``url_path``, ``uri_template``, ``authenticated``, ``requested_server_name``, ``source_ip``, ``sourced_metadata`` with route metadata, policy ``condition`` and ``checked_condition``, and other extensions"
  ``matcher``, "Source and destination IP and port, direct source IP, network namespace and filter state inputs", "All other inputs"

.. _config_udp_session_filters_rbac_stats:

Statistics
----------

The filter outputs statistics in the *<stat_prefix>.rbac.* namespace.

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  allowed, Counter, Total sessions that were allowed
  denied, Counter, Total sessions that were denied
  shadow_allowed, Counter, Total sessions that would be allowed by the filter's shadow rules
  shadow_denied, Counter, Total sessions that would be denied by the filter's shadow rules

.. _config_udp_session_filters_rbac_dynamic_metadata:

Dynamic Metadata
----------------

The filter emits the following dynamic metadata. The shadow keys are in the
``envoy.filters.udp.session.rbac`` namespace and are set only when shadow rules are configured.
:ref:`shadow_rules_stat_prefix <envoy_v3_api_field_extensions.filters.udp.udp_proxy.session.rbac.v3.RBAC.shadow_rules_stat_prefix>`
adds an extra prefix to the shadow keys.

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  shadow_effective_policy_id, string, The effective shadow policy ID matching the action (if any).
  shadow_engine_result, string, The engine result for the shadow rules (i.e. either ``allowed`` or ``denied``).
  access_log_hint, boolean, Whether the session should be logged. This metadata is shared and set under the key namespace 'envoy.common' (See :ref:`Shared Dynamic Metadata<shared_dynamic_metadata>`).

For an enforced deny, the filter sets the session's connection termination details to
``rbac_access_denied_matched_policy[<policy>]``, which session access logs can print with
``%CONNECTION_TERMINATION_DETAILS%``.
