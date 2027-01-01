Fixed the api_key_auth filter re-serializing the whole query string when ``hide_credentials: true``
removes a key carried in a query parameter. The filter now removes the key parameter in place and
forwards the remaining query exactly as sent: same order, same encoding, and no ``=`` appended to
valueless parameters. Previously, decoded structural characters (``%26``, ``%3D``, ``%23``) in
other parameters re-entered the forwarded ``:path`` as live separators, so the query the upstream
received could differ structurally from the one the filter authenticated.
