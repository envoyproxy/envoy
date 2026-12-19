The upstream reverse-tunnel socket interface now reports ``idle_unexpected_data`` as the
``close_reason`` of a ``tunnel_closed`` lifecycle event when an idle tunnel reaches
``ping_failure_threshold`` misses and any of them was a read holding bytes that are not ``RPING``.
Such a close was reported as ``idle_ping_timeout``.
