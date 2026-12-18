Fixed reset detection on SSL connections whose transport reports an error without setting
``errno``, such as user-space transport sockets or errors injected by test tooling. The SSL
library mirrors ``errno`` onto its error queue when the transport reports a fatal error, and the
zeroed value it picked up prevented the failure from being reported as a connection reset.
