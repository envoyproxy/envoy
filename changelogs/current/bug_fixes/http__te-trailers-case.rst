http: fixed the ``TE`` header sanitizer stripping a ``trailers`` token that was not all lowercase (for example ``TE: Trailers``). The token is now matched case-insensitively and normalized to ``trailers``.

