The Ubuntu-based container images (``envoy``, ``envoy-debug``, ``envoy-contrib``,
``envoy-contrib-debug`` and ``envoy-tools``) are now based on Ubuntu 24.04 (previously 22.04). The
``uid`` and ``gid`` of the ``envoy`` user are unchanged (``101``), and the default ``ubuntu`` user
of the base image (``uid`` ``1000``) is removed, so that ``ENVOY_UID`` can still be set to it. The
``tzdata`` of the base image no longer includes the legacy timezone names (eg ``US/Pacific``),
which are in the ``tzdata-legacy`` package.
