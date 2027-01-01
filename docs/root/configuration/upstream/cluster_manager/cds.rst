.. _config_cluster_manager_cds:

Cluster discovery service (CDS)
===============================

The cluster discovery service (CDS) is an optional API that Envoy will call to dynamically fetch
cluster manager members. Envoy will reconcile the API response and add, modify, or remove known
clusters depending on what is required.

.. note::

  Any clusters that are statically defined within the Envoy configuration cannot be modified or
  removed via the CDS API.

* :ref:`v3 CDS API <v3_grpc_streaming_endpoints>`

Default resources
-----------------

By default, CDS subscribes to all clusters. To subscribe to a specific set of clusters instead, set
:ref:`cds_default_resources
<envoy_v3_api_field_config.bootstrap.v3.Bootstrap.DynamicResources.cds_default_resources>`. Its
entries are cluster names (or ``<prefix>/*`` glob collections) and are sent in
``DeltaDiscoveryRequest.resource_names_subscribe`` as they are. A lone ``*`` subscribes to all
clusters; when it is the only resource, the xDS client may send it in the equivalent legacy form
with no resource names.

``cds_default_resources`` currently only supports Delta xDS: :ref:`cds_config
<envoy_v3_api_field_config.bootstrap.v3.Bootstrap.DynamicResources.cds_config>` must use
``DELTA_GRPC`` or ``ADS`` (with ``ads_config.api_type`` set to ``DELTA_GRPC``). ``xdstp://`` names
are not supported yet.

Statistics
----------

CDS has a :ref:`statistics <subscription_statistics>` tree rooted at *cluster_manager.cds.*
