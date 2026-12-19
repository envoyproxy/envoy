Updated the :ref:`A2A filter <config_http_filters_a2a>` to parse the whole request body instead of
stopping once the fields for the request's method were collected. A key repeated after that point,
such as a second ``method``, was never parsed, so the dynamic metadata kept the earlier value while
a last-key-wins upstream acted on the later one. Parsing now finishes when the root JSON object
closes, and a repeated key updates the extracted value. A body larger than
``max_request_body_size`` is now rejected with ``413`` even when the extracted fields come before
the limit.
