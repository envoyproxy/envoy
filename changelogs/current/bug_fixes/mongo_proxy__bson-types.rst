Fixed the :ref:`MongoDB filter <config_network_filters_mongo_proxy>` to parse all BSON types. Previously, a value of the
type Decimal128, MinKey, MaxKey, JavaScript code, or one of the deprecated types Undefined, DBPointer and JavaScript
code with scope was counted in ``decoding_error`` and ended the decoding of the connection.
