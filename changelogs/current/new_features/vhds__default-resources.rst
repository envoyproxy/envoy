Added experimental :ref:`default_resources <envoy_v3_api_field_config.route.v3.Vhds.default_resources>`
(:ref:`ResourceCollection <envoy_v3_api_msg_config.core.v3.ResourceCollection>`) to
:ref:`Vhds <envoy_v3_api_msg_config.route.v3.Vhds>`, allowing operators to specify unique
:ref:`resources <envoy_v3_api_field_config.core.v3.ResourceCollection.resources>` sent verbatim for
the VHDS Delta xDS subscription. When ``default_resources`` is set explicitly, ``resources`` must be
non-empty and ``*`` must be the only element if present. When ``default_resources`` is unset, VHDS
keeps starting with an empty resource list.
