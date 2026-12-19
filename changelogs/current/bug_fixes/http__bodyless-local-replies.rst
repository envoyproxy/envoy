Fixed local replies with status 204 or 304 sending a configured body, which could desynchronize
HTTP/1 keep-alive connections. Non-gRPC local replies with these statuses now discard the body
after rewriting and remove ``Content-Length`` and ``Content-Type``, including for HEAD requests.
