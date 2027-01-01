.. _config_listener_filters_original_dst:

Original Destination
====================

Linux
-----

Original destination listener filter reads the SO_ORIGINAL_DST socket option set when a connection
has been redirected by an iptables REDIRECT target, or by an iptables TPROXY target in combination
with setting the listener's :ref:`transparent <envoy_v3_api_field_config.listener.v3.Listener.transparent>` option.

Windows
-------

Original destination listener filter reads the SO_ORIGINAL_DST socket option set when a connection has been redirected by an
`HNS <https://docs.microsoft.com/en-us/virtualization/windowscontainers/container-networking/architecture#container-network-management-with-host-network-service>`_
policy applied to a container endpoint. For this filter to work the
:ref:`traffic_direction <envoy_v3_api_field_config.listener.v3.Listener.traffic_direction>` must be set
on the listener. This means that a separate listener is needed to handle inbound and outbound traffic.

Redirection is not available for use with all types of network traffic. The types of packets that are supported for redirection are shown in the following list:

* TCP/IPv4
* UDP
* Raw UDPv4 without the header include option
* Raw ICMP

For more info see `Using Bind or Connect Redirection <https://docs.microsoft.com/en-us/windows-hardware/drivers/network/using-bind-or-connect-redirection>`_

.. note::

    At the time of writing (February 2021) the OS support for original destination is only available through the
    `Windows insider program <https://insider.windows.com/en-us/for-developers>`_.
    The feature will be fully supported in the upcoming Windows Server release, see
    `Windows Server Release info <https://docs.microsoft.com/en-us/windows-server/get-started/windows-server-release-info>`_.

Later processing in Envoy sees the restored destination address as the connection's local address,
rather than the address at which the listener is listening at. Furthermore, :ref:`an original
destination cluster <arch_overview_service_discovery_types_original_destination>` may be used to
forward HTTP requests or TCP connections to the restored destination address.

Destination port from filter state
----------------------------------

On sockets with an IP address, the filter also reads the filter state object
``envoy.filters.listener.original_dst.local_port``. When it is present, the port of the connection's
local address is replaced with its value, after the original destination address has been restored
from the socket option. This is for ports that are translated before the connection reaches Envoy's
network namespace, where ``SO_ORIGINAL_DST`` cannot see the translation. For example, a Kubernetes
Service may forward its port 443 to a container port 10443, so that Envoy does not need to bind a
privileged port. Setting the object to ``443`` with the :ref:`set filter state listener filter
<config_listener_filters_set_filter_state>`, placed before this filter, makes later processing,
such as an upstream PROXY protocol header, see port 443 as the destination port. As with an address
restored from the socket option, a listener with :ref:`use_original_dst
<envoy_v3_api_field_config.listener.v3.Listener.use_original_dst>` then hands the connection off to
the listener for the new port, if there is one. A value equal to the current port leaves the address
unchanged, and values outside 1-65535 are ignored.

.. yamlinclude:: _include/original-dst-local-port.yaml
    :path: static_resources.listeners[name=listener_0].listener_filters

.. note::

  The new port also applies to filter chain matching on :ref:`destination_port
  <envoy_v3_api_field_config.listener.v3.FilterChainMatch.destination_port>`. An :ref:`original
  destination cluster <arch_overview_service_discovery_types_original_destination>` that uses the
  connection's destination address connects to the new port, unless :ref:`upstream_port_override
  <envoy_v3_api_field_config.cluster.v3.Cluster.OriginalDstLbConfig.upstream_port_override>` is set.

  The filter state object is not carried over when ``use_original_dst`` hands the connection off to
  another listener, so an original destination filter on that listener can restore the original
  port. To keep the new port, set the object on that listener as well.

Internal listeners
------------------

Original destination listener filter reads the dynamic metadata and the filter
state objects on the user space sockets handled by the :ref:`internal listeners
<config_internal_listener>` instead of the system socket options.

Dynamic metadata for the destination address is expected to be placed into the
key `envoy.filters.listener.original_dst` under the field `local` and should
contain a string with an IP and a port address. In the absence of the dynamic
metadata, the filter state is consulted.

The filter state objects consumed by this filter are:

* `envoy.filters.listener.original_dst.local_ip` for the destination address
* `envoy.filters.listener.original_dst.source_ip` for the source address

Note that :ref:`internal upstream transport
<config_internal_upstream_transport>` should be used for passing the dynamic
metadata from an endpoint host to the socket metadata and/or the filter state
objects that are shared with the upstream connection through a user space
socket to the internal listeners.

* This filter should be configured with the type URL ``type.googleapis.com/envoy.extensions.filters.listener.original_dst.v3.OriginalDst``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.filters.listener.original_dst.v3.OriginalDst>`

.. _config_listener_filters_original_dst_stats:

Statistics
----------

This filter has a statistics tree rooted at *listener.<address>.original_dst.* (or
*listener.<stat_prefix>.original_dst.* if the listener's
:ref:`stat_prefix <envoy_v3_api_field_config.listener.v3.Listener.stat_prefix>` is non-empty). Each
connection that the filter runs on and whose address is an IP address counts in exactly one of the
following counters, by how the filter's original destination lookup ended. A connection that a
:ref:`filter_disabled <envoy_v3_api_field_config.listener.v3.ListenerFilter.filter_disabled>`
matcher skips, or a connection to an internal listener, counts in none of them.

.. list-table::
  :header-rows: 1
  :widths: 1, 1, 2

  * - Name
    - Type
    - Description

  * - lookup_success
    - Counter
    - Total connections whose original destination the ``SO_ORIGINAL_DST`` socket option returned.
      A connection that connection tracking tracks but that was not redirected gets its own local
      address.

  * - lookup_transparent_fallback
    - Counter
    - Total connections whose ``SO_ORIGINAL_DST`` lookup failed on a socket with ``IP_TRANSPARENT``
      or ``IPV6_TRANSPARENT`` set, such as one a
      :ref:`transparent <envoy_v3_api_field_config.listener.v3.Listener.transparent>` listener
      accepts, so the filter used the local address of the socket instead. These connections are
      not split by the error of the lookup.

  * - lookup_not_found
    - Counter
    - Total connections whose lookup failed with ``ENOENT``, since no connection tracking entry
      matches the connection, such as for a flow whose entry expired, was evicted or sits in another
      zone, or in a network namespace that tracks no connections. The connection keeps the local
      address it was accepted on.

  * - lookup_not_supported
    - Counter
    - Total connections whose lookup failed with ``ENOPROTOOPT``, since nothing serves the option,
      such as on a host without connection tracking or a platform without ``SO_ORIGINAL_DST``. The
      connection keeps the local address it was accepted on.

  * - lookup_error
    - Counter
    - Total connections whose lookup failed for another reason, such as with ``EOPNOTSUPP`` for a
      Multipath TCP connection that has not fallen back to TCP, or returned an address the filter
      could not read. The connection keeps the local address it was accepted on. The filter logs
      each such lookup at debug level, with its errno when it has one.
