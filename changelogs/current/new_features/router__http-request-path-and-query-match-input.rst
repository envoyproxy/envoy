Added the :ref:`HttpRequestPathMatchInput <envoy_v3_api_msg_type.matcher.v3.HttpRequestPathMatchInput>`
matcher input (``envoy.matching.inputs.request_path``) for matching on the request path with query
parameters and fragments stripped, optional ASCII lowercasing, and optional trailing-slash
normalization. Allowed both ``HttpRequestPathMatchInput`` and
:ref:`HttpRequestQueryParamMatchInput <envoy_v3_api_msg_type.matcher.v3.HttpRequestQueryParamMatchInput>`
in ``VirtualHost`` route matcher trees, and updated ``HttpRequestQueryParamMatchInput`` to strip URL
fragments and return ``AllDataAvailable`` when ``:path`` is absent.
