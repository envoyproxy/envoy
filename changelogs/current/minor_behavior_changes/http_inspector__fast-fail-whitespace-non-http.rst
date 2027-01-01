``http_inspector`` now strictly validates that the HTTP method is followed by ``SP``
(not other whitespace such as ``\t``, ``\f``, or ``\v``) per RFC 9112 and checks that
the request target does not contain binary control characters prior to CRLF, fast-failing
non-HTTP traffic (such as LDAP simple bind payloads with form feed ``\f`` length bytes)
instead of stalling under ``BalsaParser``. Because ``BalsaParser`` (with
``sanitize_cr_tab_in_first_line`` at ``NONE``) previously treated non-``SP`` whitespace
bytes ``<= ' '`` as whitespace, requests like ``GET\t/ HTTP/1.1`` were previously
classified as HTTP and now route to the non-HTTP filter chain. This behavior can be
temporarily reverted by setting the runtime flag
``envoy.reloadable_features.http_inspector_fast_fail_non_sp_whitespace`` to ``false``.
