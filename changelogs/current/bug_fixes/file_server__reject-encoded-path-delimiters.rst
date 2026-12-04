Fixed the ``file_server`` HTTP filter so that percent-decoding the request path can no longer
change which file is served. The filter now rejects a request with ``400`` when its path, excluding
the query string, contains a percent-encoded ``/``, ``\``, ``?`` or NUL. Previously the filter
decoded these before mapping the path to a file, so with the default
:ref:`path_with_escaped_slashes_action
<envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.path_with_escaped_slashes_action>`
a request for ``/static%2Fsecret.txt`` was matched by routes and path-based policies as one path
segment but served the file ``secret.txt`` under ``/static``.
