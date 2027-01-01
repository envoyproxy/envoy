Added the ``envoy.overload_actions.fail_readiness`` overload action, which makes the admin
``/ready`` endpoint return HTTP 503 while saturated. Readiness recovers when the action is no
longer saturated, subject to the existing initialization and health check state. The action is
opt-in and does not change other health checks or drain connections.
