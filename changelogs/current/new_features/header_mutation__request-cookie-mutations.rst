Added :ref:`request_cookie_rules
<envoy_v3_api_field_extensions.filters.http.header_mutation.v3.Mutations.request_cookie_rules>` to the
header mutation filter, to remove the request cookies whose names match ``disallowed_cookies``, or
keep only the cookies that match ``allowed_cookies``. The other cookies are forwarded unchanged,
apart from the separators between them.
