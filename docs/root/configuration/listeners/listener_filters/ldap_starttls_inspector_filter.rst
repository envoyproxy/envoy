.. _config_listener_filters_ldap_starttls_inspector:

LDAP StartTLS Inspector
=======================

The LDAP StartTLS Inspector listener filter answers the LDAPv3 StartTLS request (RFC 4511 section
4.14) on a new connection, so Envoy can route the TLS handshake that follows on SNI. LDAP clients
connect in cleartext and ask to upgrade with a StartTLS ``ExtendedRequest``. Without this filter the
:ref:`TLS inspector <config_listener_filters_tls_inspector>` never sees a ClientHello and can't read
the server name.

The filter reads the first LDAP message on the connection. If it is a StartTLS ``ExtendedRequest``
(request name ``1.3.6.1.4.1.1466.20037``), the filter writes a successful ``ExtendedResponse`` with
the same message ID, removes the request from the connection, and lets the rest of the listener
filter chain run. The client then starts the TLS handshake and the TLS inspector picks up the
ClientHello. If the request carries a control with criticality ``TRUE``, the filter doesn't start
TLS. It supports no controls, so it answers with the result code ``unavailableCriticalExtension``
(RFC 4511 section 4.1.11) and removes the request. Anything else is passed on untouched: other LDAP
operations, TLS (LDAPS) and non-LDAP bytes.

The filter only answers the StartTLS request, it doesn't proxy LDAP. What happens after the
handshake is up to the filter chain that matches on SNI. Since Envoy has already answered StartTLS,
the upstream never sees the request. A filter chain that passes the TLS bytes through (as in the
example below) needs an upstream that accepts a TLS handshake from the first byte, such as an LDAPS
port. Otherwise, terminate TLS in the filter chain.

.. important::

  Place this filter **before** the TLS inspector in the listener filter chain.

* This filter should be configured with the type URL ``type.googleapis.com/envoy.extensions.filters.listener.ldap_starttls_inspector.v3alpha.LdapStartTlsInspector``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.filters.listener.ldap_starttls_inspector.v3alpha.LdapStartTlsInspector>`

Example
-------

A sample filter configuration that routes on SNI:

.. yamlinclude:: _include/ldap-starttls-inspector.yaml

Limits
------

The filter looks at no more than ``max_message_size`` bytes (512 by default). A message that claims
to be larger is not treated as StartTLS, and the connection continues unchanged. If a complete first
message does not arrive within ``timeout`` (10 seconds by default), the connection is closed.

Statistics
----------

This filter has a statistics tree rooted at *ldap_starttls_inspector* with the following statistics:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  starttls_requested, Counter, Total number of StartTLS requests that were answered
  starttls_not_requested, Counter, Total number of first messages that were not a StartTLS request
  message_too_large, Counter, Total number of first messages larger than ``max_message_size``
  message_timeout, Counter, Total number of connections closed because no complete message arrived in time
  critical_control_rejected, Counter, Total number of StartTLS requests with an unsupported critical control that were answered with ``unavailableCriticalExtension``
  protocol_error, Counter, Total number of first messages that started like LDAP but had malformed BER
  write_failed, Counter, Total number of StartTLS responses that could not be written
  bytes_processed, Histogram, Number of bytes inspected per connection
