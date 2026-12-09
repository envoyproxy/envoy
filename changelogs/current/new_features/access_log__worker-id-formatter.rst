Added the built-in :ref:`WORKER_ID <config_access_log_format_worker_id>` substitution formatter.
``WORKER_ID`` reflects the zero-based index of the worker executing the request. The value renders
as ``"-"`` if we are not able to determine the worker id.

The value is unspecified on non-worker threads (rendering as ``"-"`` in text format unless
omit_empty_values is enabled, or as null/omitted in JSON).
