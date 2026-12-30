Fixed ``Http::Utility::QueryParamsMulti::toString()`` re-serializing percent-decoded query
parameters without re-encoding them: a filter that round-tripped a decoded query (api_key_auth's
``hide_credentials``, header_mutation's ``query_parameter_mutations``, jwt_authn's legacy removal
path) could be made by a remote client to inject extra query parameters or a fragment into the
forwarded ``:path``. Keys and values of a decoded ``QueryParamsMulti`` are now percent-encoded in
``toString()``; round trips of undecoded parameters (AWS SigV4 signing, OAuth2 redirect building,
the admin interface) are byte-for-byte unchanged.
