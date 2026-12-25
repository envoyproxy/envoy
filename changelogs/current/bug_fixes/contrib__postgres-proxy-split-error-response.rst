Fixed a crash in the ``postgres_proxy`` network filter (contrib) when an ``ErrorResponse`` message
from the server was split right before a field or before the terminating zero.
