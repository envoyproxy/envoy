:ref:`HttpRequestQueryParamMatchInput <envoy_v3_api_msg_type.matcher.v3.HttpRequestQueryParamMatchInput>`
now returns ``AllDataAvailable`` (``NoData()``) instead of ``NotAvailable`` when request headers
are present without a ``:path`` header (for example, HTTP/1 ``CONNECT`` requests), allowing
matching to continue to subsequent rules and ``on_no_match``. This behavior can be temporarily
reverted by setting runtime guard
``envoy.reloadable_features.matching_query_params_input_missing_path`` to ``false``.
