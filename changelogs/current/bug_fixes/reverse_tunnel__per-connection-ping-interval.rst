Fixed an issue where ``UpstreamSocketManager`` stored a single worker-wide ``ping_interval``
from the first accepted tunnel, causing reverse tunnel filter chains with different
``ping_interval`` values to inherit the wrong keepalive interval and timeout.
