Added :ref:`forward_authorization_query_parameters <envoy_v3_api_field_extensions.filters.http.oauth2.v3.OAuth2Config.forward_authorization_query_parameters>`
to allow forwarding an explicit allowlist of query parameters (such as ``login_hint``, ``domain_hint``, ``ui_locales``, or ``prompt``)
from incoming unauthenticated requests to the OAuth2 ``authorization_endpoint``.
