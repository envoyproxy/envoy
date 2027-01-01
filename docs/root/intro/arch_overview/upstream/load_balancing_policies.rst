.. _arch_overview_load_balancing_policies:

Load balancing policies
=======================

Extendable load balancing policies can be
:ref:`configured <envoy_v3_api_field_config.cluster.v3.Cluster.load_balancing_policy>` separately for each cluster, also by calling
:ref:`APIs <envoy_v3_api_config_load_balancer_policies>`.

Developers can implement custom, configurable policies in C++.

Asynchronous load balancing is now in alpha for HTTP requests.  It is not yet supported for TCP proxying, redis, etc.
Asynchronous load balacing adds C++ APIs to allow c++ chooseHost calls to be asynchronous, to allow delegating host
selection to consult a sidecar, do DNS resolution etc.

The async client, which xDS, Envoy gRPC, request mirroring and many filters use, holds the request body and trailers
it is sent while the host is selected, up to the stream's buffer limit, and sends them once the host is selected.
A stream sent more than its buffer limit before the host is selected is reset.

The subset load balancer does not currently support inner load balancers which are asynchronous.

.. note::

  In the past, Envoy used an
  :ref:`enum <envoy_v3_api_field_config.cluster.v3.Cluster.lb_policy>`
  to specify load balancing policies. This ``enum`` is still supported for
  backward compatibility, but deprecated.

  :ref:`extendable load balancing policies <envoy_v3_api_config_load_balancer_policies>`
  should be used instead.

Taking :ref:`random load balancing policy <envoy_v3_api_msg_extensions.load_balancing_policies.random.v3.Random>`
as an example:

.. yamlinclude:: _include/load-balancing-policies.yaml
    :path: static_resources.clusters[name=example_cluster]
