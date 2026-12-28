Envoy now unpacks the ``typed_config`` of a cluster's or the bootstrap's
:ref:`local_address_selector <envoy_v3_api_field_config.core.v3.BindConfig.local_address_selector>`
into the selector's config type, for every selector whose config type is not
``google.protobuf.Empty``. Previously the config was only used to look up the selector. Envoy
unpacks a packed config without checking its fields, so only a config that does not parse is newly
rejected. A config given as a ``TypedStruct`` is converted from JSON, so fields that the config type
does not have can now cause a warning, or a rejection under strict validation.
