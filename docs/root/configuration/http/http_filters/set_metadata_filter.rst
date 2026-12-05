.. _config_http_filters_set_metadata:

Set Metadata
============

* This filter should be configured with the type URL ``type.googleapis.com/envoy.extensions.filters.http.set_metadata.v3.Config``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.filters.http.set_metadata.v3.Config>`

The Set Metadata filter adds or updates dynamic metadata with static or dynamically formatted data.
This filter is useful for attaching contextual information to requests that can be consumed by other
filters, used for load balancing decisions, included in access logs, or utilized for routing decisions.

The filter supports both untyped metadata (using ``google.protobuf.Struct``) and typed metadata
(using ``google.protobuf.Any``). Dynamic metadata values are updated according to specific merge
rules that vary based on the value type and the ``allow_overwrite`` configuration.

Common use cases include:

* Tagging requests with environment or service information for downstream processing.
* Adding routing hints for load balancer subset selection.
* Enriching access logs with additional context.
* Storing computed values for use by subsequent filters in the chain.

Configuration
-------------

The filter can be configured with multiple metadata entries, each targeting a specific namespace.
Each entry can contain static values, copy a filter state object via
``filter_state``, or use the deprecated legacy configuration format. If an entry sets more than one
of ``filter_state``, ``value`` and ``typed_value``, ``filter_state`` takes precedence, then ``value``,
then ``typed_value``.

Metadata Merge Rules
--------------------

Dynamic metadata values are updated with the following rules. If a key does not exist, it is copied into the current metadata. If the key exists, the following rules apply:

* **Typed metadata values**: When :ref:`typed_value <envoy_v3_api_field_extensions.filters.http.set_metadata.v3.Metadata.typed_value>` is used, it will overwrite existing values if and only if :ref:`allow_overwrite <envoy_v3_api_field_extensions.filters.http.set_metadata.v3.Metadata.allow_overwrite>` is set to ``true``. Otherwise, the operation is skipped.

* **Filter state values**: When :ref:`filter_state <envoy_v3_api_field_extensions.filters.http.set_metadata.v3.Metadata.filter_state>` is used, the filter state object is serialized to a ``google.protobuf.Any`` and written to the typed metadata following the same rules as ``typed_value``.

* **Untyped metadata values**: When :ref:`value <envoy_v3_api_field_extensions.filters.http.set_metadata.v3.Metadata.value>` is used and ``allow_overwrite`` is set to ``true``, or when the deprecated :ref:`value <envoy_v3_api_field_extensions.filters.http.set_metadata.v3.Config.value>` field is used, values are merged using the following scheme:

  - **Different type values**: The existing value is replaced entirely.
  - **Scalar values** (null, string, number, boolean): The existing value is replaced.
  - **Lists**: New values are appended to the existing list.
  - **Structures**: The merge rules are applied recursively to nested structures.

Merge Example
^^^^^^^^^^^^^

For instance, if the namespace already contains this structure:

.. code-block:: yaml

   myint: 1
   mylist: ["a"]
   mykey: ["val"]
   mytags:
     tag0: 1

and the value to set is:

.. yamlinclude:: _include/set-metadata-merge.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.set_metadata]
       typed_config.metadata[1].value

After applying this filter, the namespace will contain:

.. code-block:: yaml

   myint: 2
   mylist: ["a","b","c"]
   mykey: 1
   mytags:
     tag0: 1
     tag1: 1

Configuration Examples
----------------------

Basic Static Metadata
^^^^^^^^^^^^^^^^^^^^^^

A simple configuration that adds static metadata to the ``envoy.lb`` namespace:

.. yamlinclude:: _include/set-metadata-basic-static.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.set_metadata]

Multiple Metadata Entries
^^^^^^^^^^^^^^^^^^^^^^^^^^

Configuration with multiple metadata entries targeting different namespaces:

.. yamlinclude:: _include/set-metadata-multiple-entries.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.set_metadata]

Typed Metadata Configuration
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Configuration using typed metadata with ``google.protobuf.Any``:

.. yamlinclude:: _include/set-metadata-typed-configuration.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.set_metadata]

Overwrite Control
^^^^^^^^^^^^^^^^^

Configuration demonstrating overwrite control behavior:

.. yamlinclude:: _include/set-metadata-overwrite-control.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.set_metadata]

.. note::

   In the above example, the final metadata will contain:
   ``counter: 3``, ``list: ["first", "third"]``, and ``new_field: "added"``.
   The second entry is ignored because ``allow_overwrite`` is not set.

Statistics
----------

The Set Metadata filter outputs statistics in the ``http.<stat_prefix>.set_metadata.`` namespace.
The :ref:`stat prefix <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.stat_prefix>`
comes from the owning HTTP connection manager.

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  overwrite_denied, Counter, Total number of denied attempts to overwrite an existing metadata value when ``allow_overwrite`` is ``false``
  filter_state_not_found, Counter, Total number of times a configured ``filter_state`` key was not present in the stream's filter state
  filter_state_not_serializable, Counter, Total number of times a configured ``filter_state`` object supported neither proto nor string serialization
