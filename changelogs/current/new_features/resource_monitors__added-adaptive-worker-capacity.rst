Added the
:ref:`envoy.resource_monitors.adaptive_worker_capacity <extension_envoy.resource_monitors.adaptive_worker_capacity>`
synchronous-feedback resource monitor extension. Each worker tracks real-time burst capacity via a dynamic token
bucket (``0.0`` pressure at full headroom, ``1.0`` when exhausted) whose refill rate adapts log-linearly to
track ``target_worker_utilization``.
