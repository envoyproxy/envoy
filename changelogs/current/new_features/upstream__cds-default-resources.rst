Added experimental :ref:`cds_default_resources
<envoy_v3_api_field_config.bootstrap.v3.Bootstrap.DynamicResources.cds_default_resources>`
(:ref:`ResourceCollection <envoy_v3_api_msg_config.core.v3.ResourceCollection>`) to
:ref:`DynamicResources <envoy_v3_api_msg_config.bootstrap.v3.Bootstrap.DynamicResources>`, allowing
operators to specify unique
:ref:`individual_resources <envoy_v3_api_field_config.core.v3.ResourceCollection.individual_resources>`
and :ref:`collection_resources <envoy_v3_api_field_config.core.v3.ResourceCollection.collection_resources>`
for Delta CDS subscriptions. When ``cds_default_resources`` is set explicitly, ``cds_config`` must
use Delta xDS (``DELTA_GRPC`` or ``ADS`` with ``DELTA_GRPC``), at least one resource must be
specified, collection resources must be ``*`` or ``<prefix>/*`` globs (list collections are not
supported yet), ``*`` must be the only resource if present, and ``xdstp://`` names are not supported
yet. When ``cds_default_resources`` is unset, CDS keeps subscribing to all clusters.
