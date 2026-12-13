.. _config_network_filters_kafka_broker:

Kafka Broker filter
===================

The Apache Kafka broker filter decodes the client protocol for
`Apache Kafka <https://kafka.apache.org/>`_, both the requests and responses in the payload.
The message versions in `Kafka 3.8.0 <http://kafka.apache.org/38/protocol.html#protocol_api_keys>`_
are supported.

By default the filter attempts not to influence the communication between client and brokers, so
the messages that could not be decoded (due to Kafka client or broker running a newer version than
supported by this filter) are forwarded as-is. However this requires the upstream Kafka cluster to
be configured in proxy-aware fashion (see :ref:`config_network_filters_kafka_broker_config_no_mutation`).

If configured to mutate the received traffic, Envoy broker filter can be used to proxy a Kafka broker
without any changes in the broker configuration.
This requires the broker filter to be provided with rewrite rules so the addresses advertised by
the Kafka brokers can be changed to the Envoy listener addresses
(see :ref:`config_network_filters_kafka_broker_config_with_mutation`).

* This filter should be configured with the type URL ``type.googleapis.com/envoy.extensions.filters.network.kafka_broker.v3.KafkaBroker``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.filters.network.kafka_broker.v3.KafkaBroker>`

.. attention::

   The Kafka broker filter is only included in :ref:`contrib images <install_contrib>`

.. attention::

   The kafka_broker filter is experimental and is currently under active development.
   Capabilities will be expanded over time and the configuration structures are likely to change.

.. _config_network_filters_kafka_broker_config_no_mutation:

Configuration (no traffic mutation)
-----------------------------------

The Kafka Broker filter can run without rewriting any requests / responses.

The filter should be chained with the TCP proxy filter as shown in the snippet below:

.. yamlinclude:: _include/kafka-broker-filter.yaml
    :path: static_resources

The Kafka broker then needs to advertise the Envoy listener port instead of its own -
this makes the downstream clients make any new connections to Envoy only.

.. code-block:: text

  # Listener value needs to be equal to cluster value in Envoy config
  # (will receive payloads from Envoy).
  listeners=PLAINTEXT://127.0.0.1:9092

  # Advertised listener value needs to be equal to Envoy's listener
  # (will make clients discovering this broker talk to it through Envoy).
  advertised.listeners=PLAINTEXT://127.0.0.1:19092

.. _config_network_filters_kafka_broker_config_with_mutation:

Configuration (with traffic mutation)
-------------------------------------

The Kafka Broker filter can mutate the contents of received responses to enable easier proxying
of Kafka clusters.

The below example shows a configuration for an Envoy instance that attempts to proxy brokers
in 2-node cluster:

.. yamlinclude:: _include/kafka-broker-filter-mutation.yaml
    :path: static_resources

The address rewrite rules should cover all brokers present in the cluster - YAML blocks can be
used to avoid repetition.

The responses that can be mutated are:

* metadata (all partition discovery operations),
* find coordinator (used by consumer groups and transactions),
* describe cluster.

.. _config_network_filters_kafka_broker_debugging:

Filtering requests
------------------

Broker filter can be used to filter out unwanted types of requests, e.g. fetch ones or produce ones.
Both allowlist and denylist are possible.

For example to allow only basic producer acces we can limit the access to the related requests:

.. yamlinclude:: _include/kafka-broker-filter-api-keys.yaml
    :path:
       static_resources.listeners[name=producer_only]
       filter_chains[0]
       filters[name=envoy.filters.network.kafka_broker]

To disable consumers' read capability, we can just disable Fetch requests:

.. yamlinclude:: _include/kafka-broker-filter-api-keys.yaml
    :path:
       static_resources.listeners[name=no_fetch]
       filter_chains[0]
       filters[name=envoy.filters.network.kafka_broker]

Debugging
---------

Java clients can see the hosts used if they set the log level of
`org.apache.kafka.clients.NetworkClient` to `debug` - only Envoy's listeners should be visible
in the logs.

.. code-block:: text

  [DEBUG] [NetworkClient] Initiating connection to node localhost:19092 (id: -1 rack: null) using address localhost/127.0.0.1
  [DEBUG] [NetworkClient] Completed connection to node -1. Fetching API versions.
  [DEBUG] [NetworkClient] Initiating connection to node localhost:19092 (id: 1 rack: null) using address localhost/127.0.0.1
  [DEBUG] [NetworkClient] Completed connection to node 1. Fetching API versions.
  [DEBUG] [NetworkClient] Initiating connection to node localhost:19094 (id: 3 rack: null) using address localhost/127.0.0.1
  [DEBUG] [NetworkClient] Initiating connection to node localhost:19093 (id: 2 rack: null) using address localhost/127.0.0.1
  [DEBUG] [NetworkClient] Completed connection to node 2. Fetching API versions.
  [DEBUG] [NetworkClient] Completed connection to node 3. Fetching API versions.

.. _config_network_filters_kafka_broker_stats:

Statistics
----------

Every configured Kafka Broker filter has statistics rooted at *kafka.<stat_prefix>.*, with multiple
statistics per message type.

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  request.TYPE, Counter, Number of times a request of particular type was received from Kafka client
  request.unknown, Counter, Number of times a request with format not recognized by this filter was received
  request.failure, Counter, Number of times a request with invalid format was received or other processing exception occurred
  response.TYPE, Counter, Number of times a response of particular type was received from Kafka broker
  response.TYPE_duration, Histogram, Response generation time in milliseconds
  response.unknown, Counter, Number of times a response with format not recognized by this filter was received
  response.failure, Counter, Number of times a response with invalid format was received or other processing exception occurred
