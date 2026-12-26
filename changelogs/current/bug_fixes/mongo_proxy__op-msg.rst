Fixed the :ref:`MongoDB filter <config_network_filters_mongo_proxy>` to decode ``OP_MSG`` messages, which the
clients of MongoDB 3.6 and later use for all commands. Previously, the first ``OP_MSG`` message was counted in
``decoding_error`` and ended the decoding of the connection, so there were no access logs and no :ref:`dynamic metadata
<config_network_filters_mongo_proxy_dynamic_metadata>` for these clients. The dynamic metadata now includes the
operations ``update`` and ``delete``. This change can be temporarily reverted by setting the runtime guard
``envoy.reloadable_features.mongo_proxy_decode_op_msg`` to ``false``.
