Fixed the ``mcp_router`` HTTP filter skipping ``ENFORCE`` session identity validation for requests
that carry no ``Mcp-Session-Id``. Such requests are valid when backends do not return session IDs,
but they reached backends without any identity check. Under ``ENFORCE`` they are now rejected with a
403 error when the identity cannot be extracted, and a session the filter mints for them through
``lazy_initialization`` is bound to the authenticated identity instead of an empty subject.
