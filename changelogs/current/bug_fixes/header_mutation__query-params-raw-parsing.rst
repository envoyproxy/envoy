Fixed the header_mutation filter percent-decoding the whole query string and re-serializing it raw
when ``query_parameter_mutations`` is configured: encoded structure in the client's query (such as
``%26``, ``%23``, ``%3D``) re-entered the forwarded request-target as live separators, allowing a
crafted query to inject extra parameters or move part of the query into the URI fragment. The
query string is now parsed without decoding, so untouched parameters are forwarded byte-for-byte
and only the values the filter itself adds are URL-encoded (exactly once). Mutations now match raw
keys, which matches ext_authz semantics and can only narrow which requests a mutation applies to.
