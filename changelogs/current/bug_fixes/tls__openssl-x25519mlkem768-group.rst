Fixed the reported TLS group of ``X25519MLKEM768`` connections in OpenSSL builds. Such connections
were not counted in the ``ssl.curves.X25519MLKEM768`` statistic, and the ``%DOWNSTREAM_TLS_GROUP%``
and ``%UPSTREAM_TLS_GROUP%`` access log operators had no value for them.
