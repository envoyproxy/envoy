Added ``graceful_host_removal`` to ``Cluster.EdsClusterConfig`` to retain healthy removed EDS hosts
as ``PENDING_DYNAMIC_REMOVAL`` while replacement endpoints warm up via active health checking until
``healthy_panic_threshold`` is met or initial health checks complete.
