Updated the :ref:`A2A filter <config_http_filters_a2a>` to parse the whole request body instead of
stopping once the fields for the request's method were collected, so its dynamic metadata matches
what a last-key-wins upstream acts on. A repeated key now replaces the earlier value, including a
repeated object or list such as ``params``, and the last ``jsonrpc`` and ``method`` decide whether
the request is valid. Each value is stored under its own key, so a key containing ``.`` or an object
with an empty key no longer overwrites another field. Parsing completes at the end of the stream,
including a body that ends with trailers, so bytes after the root JSON value are rejected with
``400``, and a body larger than ``max_request_body_size`` is rejected with ``413`` even when the
root object closes before the limit.
