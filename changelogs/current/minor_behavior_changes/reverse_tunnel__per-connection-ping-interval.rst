The upstream reverse tunnel socket interface now keeps each tunnel's ``ping_interval`` from the
``reverse_tunnel`` filter that accepted it. Before, every tunnel on a worker used the interval of
the first one accepted there, so filter chains with different ``ping_interval`` values shared one.
The interval and the ping response timeout (half the interval) now apply at millisecond precision:
a sub-second or fractional ``ping_interval`` is no longer rounded down to whole seconds, and an odd
number of seconds no longer rounds the response timeout down (``3s`` now waits ``1.5s``, not ``1s``).
