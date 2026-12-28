Fixed the ``api_key_auth`` filter dropping filter-level ``forwarding`` configuration when a
per-route configuration was present without its own ``forwarding`` section. The identity
header forwarding and ``hide_credentials`` from the filter level now remain in effect unless
the per-route configuration explicitly sets ``forwarding``.
