Updated the :ref:`A2A filter <config_http_filters_a2a>` to parse the whole request body instead of
stopping once the fields for the request's method were collected, so its dynamic metadata matches
what a last-key-wins upstream acts on. A repeated key now replaces the earlier value, including a
repeated object or list such as ``params``, and the last ``jsonrpc`` and ``method`` decide whether
the request is valid. Each value is stored under its own key, so a key containing ``.`` or an object
with an empty key no longer overwrites another field. Parsing completes at the end of the stream,
including a body that ends with trailers, so bytes after the root JSON value are rejected with
``400``, and a body larger than ``max_request_body_size`` is rejected with ``413`` even when the
root object closes before the limit. A body that ends with trailers could skip the ``REJECT`` check
before, and a JSON POST whose body is empty or unfinished and ends with trailers now gets a ``400``
in both modes. A body whose root is a list, such as a batch, is not a valid request, so ``REJECT``
mode rejects it even when its first element is a valid request. With ``max_request_body_size`` set
to ``0``, a body that grows past the stream's buffer limit while the filter holds it is rejected
with ``413`` instead of waiting until a timeout, and that reply counts in
``downstream_rq_too_large``, not in the filter's ``body_too_large``. A value under an empty key now
replaces an earlier object or list under the same key.
