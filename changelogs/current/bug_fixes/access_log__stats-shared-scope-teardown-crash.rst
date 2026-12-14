Fixed a crash in the ``envoy.access_loggers.stats`` access logger when a scope configured with
:ref:`sharing_name <envoy_v3_api_field_type.v3.Scope.sharing_name>` was destroyed after the main
thread dispatcher, e.g. at the end of ``--mode validate``, which crashed right after printing
``configuration ... OK``. Releasing a shared scope no longer posts to the main thread dispatcher.
