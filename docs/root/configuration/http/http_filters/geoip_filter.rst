.. _config_http_filters_geoip:

IP Geolocation Filter
=========================
This filter decorates HTTP requests with the geolocation data.
Filter uses client address to lookup information (e.g., client's city, country) in the geolocation provider database.
Upon a successful lookup request will be enriched with the configured geolocation header and the value from the database.
The configured geolocation headers are removed from the incoming request before the lookup, so a value a client
sent is never forwarded as if the lookup had produced it: after the filter, a geolocation header is present only
if the lookup populated it. This removal can be disabled by setting the runtime guard
``envoy.reloadable_features.geoip_sanitize_geo_headers`` to ``false``, in which case a client-supplied header is
kept whenever the lookup has no value for it.
Geolocation filter emits stats for the number of the successful lookups and the number of total lookups.
English language is used for the geolocation lookups, the result of the lookup will be UTF-8 encoded.
Please note that Geolocation filter and providers are not yet supported on Windows.

Configuration
-------------
* This filter should be configured with the type URL ``type.googleapis.com/envoy.extensions.filters.http.geoip.v3.Geoip``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.filters.http.geoip.v3.Geoip>`

.. _config_geoip_providers_maxmind:

Geolocation Providers
---------------------
Currently only `Maxmind <https://www.maxmind.com/en/geoip2-services-and-databases>`_ geolocation provider is supported.
This provider should be configured with the type URL ``type.googleapis.com/envoy.extensions.geoip_providers.maxmind.v3.MaxMindConfig``.

* :ref:`v3 API reference <envoy_v3_api_msg_extensions.geoip_providers.maxmind.v3.MaxMindConfig>`

By default, Envoy rejects the configuration when a configured MaxMind database cannot be opened at
startup. Set :ref:`allow_missing_database
<envoy_v3_api_field_extensions.geoip_providers.maxmind.v3.MaxMindConfig.allow_missing_database>` to
allow startup without an unavailable database. Lookups return no data from that database until the
file appears and the provider's file watcher loads it. The directory containing the configured
database file must exist at startup so Envoy can register the watcher.

.. _config_geoip_providers_common:

* :ref:`Common provider configuration <envoy_v3_api_msg_extensions.geoip_providers.common.v3.CommonGeoipProviderConfig>`

Configuration example
---------------------

.. yamlinclude:: _include/geoip-filter.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.geoip]
       typed_config

Statistics
-------------

Geolocation HTTP filter has a statistics tree rooted at ``http.<stat_prefix>.geoip.``. The :ref:`stat prefix
<envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.stat_prefix>`
comes from the owning HTTP connection manager.

.. csv-table::
   :header: Name, Type, Description
   :widths: 1, 1, 2

   ``total``, Counter, Total number of requests for which geolocation filter was invoked.
   ``skipped``, Counter, "Total number of requests for which no geolocation lookup was attempted because no IP address was available, for example when the downstream connection was accepted on an internal listener or a Unix domain socket."

Besides Geolocation filter level statisctics, there is statistics emitted by the :ref:`Maxmind geolocation provider <envoy_v3_api_msg_extensions.geoip_providers.maxmind.v3.MaxMindConfig>`
per geolocation database type (rooted at ``<stat_prefix>.maxmind.``). Database type can be one of `city_db <https://www.maxmind.com/en/geoip2-city>`_,
`country_db <https://www.maxmind.com/en/geoip2-country>`_, `isp_db <https://www.maxmind.com/en/geoip2-isp-database>`_, `anon_db <https://dev.maxmind.com/geoip/docs/databases/anonymous-ip>`_, `asn_db <https://www.maxmind.com/en/geoip2-asn-database>`_.

.. csv-table::
   :header: Name, Type, Description
   :widths: 1, 1, 2

   ``<db_type>.total``, Counter, Total number of lookups performed for a given geolocation database file.
   ``<db_type>.hit``, Counter, Total number of successful lookups (with non empty lookup result) performed for a given geolocation database file.
   ``<db_type>.lookup_error``, Counter, Total number of errors that occurred during lookups for a given geolocation database file.

Each geolocation database file is loaded once and shared by every provider configured with that
file, so the statistics describing a file belong to no single listener. They are rooted at
``maxmind.`` instead of at ``<stat_prefix>.maxmind.``, and they include the path of the file they
describe in the statistic name, so two files of the same database type remain distinguishable.
``<db_name>`` below is the path of the database file.

.. csv-table::
   :header: Name, Type, Description
   :widths: 1, 1, 2

   ``<db_type>.<db_name>.db_reload_success``, Counter, Total number of times when the geolocation database file was reloaded successfully.
   ``<db_type>.<db_name>.db_reload_error``, Counter, Total number of times when the geolocation database file failed to reload.
   ``<db_type>.<db_name>.db_load_error``, Counter, Total number of times when the geolocation database file was unavailable during provider startup.
   ``<db_type>.<db_name>.db_build_epoch``, Gauge, The build timestamp of the geolocation database file represented as a Unix epoch value.
