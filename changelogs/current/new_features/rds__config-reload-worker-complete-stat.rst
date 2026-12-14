Added the ``config_reload_worker_complete`` :ref:`RDS statistic <config_http_conn_man_rds>`, which is
incremented once a route configuration update has been installed on every worker thread. Thrift,
Dubbo, and generic proxy RDS also expose it, under their own RDS statistics roots.
