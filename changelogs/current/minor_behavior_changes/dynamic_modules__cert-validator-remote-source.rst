The dynamic modules TLS certificate validator (``envoy.tls.cert_validator.dynamic_modules``) now
rejects a remote module source before it loads anything, and counts the rejection in
``dynamic_modules.remote_fetch_error``. It used to load a remote module that was already cached on
disk, and to start a background fetch when ``nack_on_cache_miss`` was set. Configure a local file
or a module name instead.
