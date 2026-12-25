.. _config_network_filters_mysql_proxy:

MySQL proxy
===========

The MySQL proxy filter decodes the wire protocol between the MySQL client
and server. It decodes the SQL queries in the payload (SQL99 format only).
The decoded info is emitted as dynamic metadata that can be combined with
access log filters to get detailed information on tables accessed as well
as operations performed on each table. It's a transparent filter, so it
won't affect the normal progress of client and server.

.. attention::

   The mysql_proxy filter is experimental and is currently under active
   development. Capabilities will be expanded over time and the
   configuration structures are likely to change.

.. warning::

   The mysql_proxy filter was originally tested with MySQL v5.7, although the filter may work
   with other versions of MySQL also.

   The filter won't work when client turns on SSL/TLS communication.

.. _config_network_filters_mysql_proxy_config:

Configuration
-------------

The MySQL proxy filter should be chained with the TCP proxy filter as shown
in the configuration snippet below:

.. yamlinclude:: _include/mysql-proxy-filter.yaml
    :path: static_resources.listeners[name=listener_0].filter_chains


.. _config_network_filters_mysql_proxy_stats:

Statistics
----------

Every configured MySQL proxy filter has statistics rooted at *mysql.<stat_prefix>.* with the
following statistics:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  auth_switch_request, Counter, Number of times the upstream server requested clients to switch to a different authentication method
  decoder_errors, Counter, Number of MySQL protocol decoding errors
  login_attempts, Counter, Number of login attempts
  login_failures, Counter, Number of login failures
  protocol_errors, Counter, Number of out of sequence protocol messages encountered in a session
  queries_parse_error, Counter, Number of MySQL queries parsed with errors
  queries_parsed, Counter, Number of MySQL queries successfully parsed
  sessions, Counter, Number of MySQL sessions since start
  upgraded_to_ssl, Counter, Number of sessions/connections that were upgraded to SSL

.. _config_network_filters_mysql_proxy_dynamic_metadata:

Dynamic Metadata
----------------

The MySQL filter emits the following dynamic metadata for each SQL query parsed. The query of a
prepared statement is parsed when the statement is prepared:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  <table.db>, string, The resource name in *table.db* format. The resource name defaults to the table being accessed if the database cannot be inferred.
  [], list, A list of strings representing the operations executed on the resource. Operations can be one of insert/update/select/drop/delete/create/alter/show.

.. _config_network_filters_mysql_proxy_rbac:

RBAC Enforcement on Table Accesses
----------------------------------

The dynamic metadata emitted by the MySQL filter can be used in conjunction
with the RBAC filter to control accesses to individual tables in a
database. The following configuration snippet shows an example RBAC filter
configuration that denies SQL queries with _update_ statements to the
_catalog_ table in the _productdb_ database. The RBAC filter must check every query and not only the
first data of the connection, so ``enforcement_type`` must be set to ``CONTINUOUS``.

.. note::

   The filter emits no metadata for a query that it cannot parse, so such a query does not match
   any rule. Use this in addition to the privileges of the MySQL account and not instead of them.

.. yamlinclude:: _include/mysql-proxy-filter-rbac.yaml
    :path: static_resources.listeners[name=listener_0].filter_chains
    :emphasize: [0].filters[name=envoy.filters.network.rbac]
