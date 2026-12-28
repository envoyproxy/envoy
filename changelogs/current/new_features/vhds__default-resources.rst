Added experimental :ref:`default_resources <envoy_v3_api_field_config.route.v3.Vhds.default_resources>`
(:ref:`ResourceCollection <envoy_v3_api_msg_config.core.v3.ResourceCollection>`) to
:ref:`Vhds <envoy_v3_api_msg_config.route.v3.Vhds>`, allowing operators to specify unique
:ref:`individual_resources <envoy_v3_api_field_config.core.v3.ResourceCollection.individual_resources>`
and :ref:`collection_resources <envoy_v3_api_field_config.core.v3.ResourceCollection.collection_resources>`
sent verbatim for the VHDS Delta xDS subscription. When ``default_resources`` is set explicitly, at
least one resource must be specified, collection resources must be ``*`` or ``<prefix>/*`` globs (list
collections are not supported yet), and ``*`` must be the only resource if present. When
``default_resources`` is unset, VHDS keeps starting with an empty resource list.
