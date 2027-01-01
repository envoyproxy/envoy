.. _arch_overview_runtime:

Runtime configuration
=====================

Envoy supports “runtime” configuration (also known as "feature flags"). :ref:`Runtime configuration
<config_runtime>` can be used to modify various server settings without restarting Envoy. The
runtime settings that are available depend on how the server is configured. Runtime guards which are
not expected to be transient are documented in the relevant sections of the :ref:`configuration
guide <config>`.

Runtime guards are also used as a mechanism to disable new behavior or risky changes not otherwise
guarded by configuration. Such changes will tend to introduce a temporary runtime guard that can be
used to disable the new behavior/code path. The names of these runtime guards will be included in
the release notes alongside an explanation of the change that warranted the runtime guard.

Due to this usage of runtime guards, some deployments might find it useful to set up dynamic
(filesystem, RTDS, etc.) :ref:`runtime configuration <config_runtime>` as a safety measure to be
able to quickly disable the new behavior without having to revert to an older version of Envoy or
redeploy it with a new set of static runtime flags.

See Runtime :ref:`configuration <config_runtime>` as well as the
`contributing guide <https://github.com/envoyproxy/envoy/blob/main/CONTRIBUTING.md#runtime-guarding>`_
for more information.

.. _arch_overview_runtime_restart_features:

Restart features
----------------

Runtime guards named ``envoy.restart_features.*`` can only be changed by a restart. Set them in
static layers or in the files of disk layers present at startup. Values set later, in RTDS layers or
by changing disk layers, are ignored and logged as an error. :ref:`/runtime_modify
<operations_admin_interface_runtime_modify>` rejects them with ``400 Bad Request``. Setting
``envoy.restart_features.freeze_restart_features`` to ``false`` in a static or disk layer present at
startup lets restart features change at runtime again. Ignored values are counted in
``runtime.restart_feature_ignored``. A disk layer that fails to load drops its values, so the
restart features it set are reported as removed.

``envoy.restart_features.enable_stats_explicit_tags`` is an exception: it is read before the runtime
is loaded, so it can only be set in static layers, and a value set in a disk layer is ignored and
logged as an error. See :ref:`statistics <arch_overview_statistics>`.

.. _arch_overview_runtime_breaking_changes:

Introducing a breaking change
-----------------------------

"Breaking change" is a code change that may have observable impact on existing production traffic.
When introducing a breaking change in Envoy, it desirable to surface in observability potential impact of
enabling the change. Operators can assess the impact via access logs before older behaviors are modified
or removed.

Observability for breaking changes is disabled by default. It can be enabled by setting the
:ref:`enable_breaking_changes_observability
<envoy_v3_api_field_config.bootstrap.v3.Bootstrap.enable_breaking_changes_observability>` flag in
:ref:`Bootstrap <envoy_v3_api_msg_config.bootstrap.v3.Bootstrap>`. Envoy emits observability data for
all breaking changes encountered in the traffic. Envoy stops emitting observability data when a breaking change flag
is decommissioned.

Breaking changes are subject to the
`deprecation policy <https://github.com/envoyproxy/envoy/blob/main/CONTRIBUTING.md#breaking-change-policy>`_ and are
removed after deprecation window ends.

Adding a breaking change flag introduces Envoy reloadable flag with the ``envoy.reloadable_features.<flag_name>``
name and puts tracking state in the ``BreakingChangesTracker`` class. Breaking changes are enabled by setting
the ``envoy.reloadable_features.<flag_name>`` flag in Envoy Runtime.

Presently breaking changes at the request level are tracked.

To introduce and track a breaking change:

1. Add a new flag to :repo:`source/common/runtime/breaking_changes_flags.h`.
   Define the flag inside the ``ALL_BREAKING_CHANGES`` macro list using either the ``ENABLED`` or
   ``DISABLED`` macro:

   .. code-block:: cpp

     #define ALL_BREAKING_CHANGES(ENABLED, DISABLED) \
       ENABLED(my_breaking_change)

   Use the ENABLED macro for flags that are enabled by default and DISABLED macro for flags that
   are disabled by default.

2. At the point of breaking change introduction, add the ``OBSERVED_REQUEST_BREAKING_CHANGE`` macro:

   .. code-block:: cpp

     OBSERVED_REQUEST_BREAKING_CHANGE(my_breaking_change, stream_info.filterState());

   This records the occurrence in the ``envoy.breaking_changes_tracker`` filter state object.
   The tracked breaking changes can then be logged in access logs using
   ``%FILTER_STATE(envoy.breaking_changes_tracker:PLAIN)%``.

3. To check in the code whether the breaking change is enabled or disabled, use the
   ``BREAKING_CHANGE_ENABLED`` macro, or the ``REQUEST_BREAKING_CHANGE_ENABLED`` macro to evaluate
   it with the ``StreamInfo`` of a request:

   .. code-block:: cpp

     // Without request context:
     if (BREAKING_CHANGE_ENABLED(my_breaking_change)) {
       // Code path when the breaking change is enabled.
     } else {
       // Code path when the breaking change is disabled.
     }

     // With request context:
     if (REQUEST_BREAKING_CHANGE_ENABLED(my_breaking_change, stream_info)) {
       // ...
     }

   Both macros call the :ref:`extensible runtime <arch_overview_runtime_extensible_runtime>`
   functions to evaluate the breaking change.

.. _arch_overview_runtime_breaking_changes_observability:

Enabling observability for breaking changes
-------------------------------------------

Operators can enable observability for breaking changes to monitor their occurrence in production
traffic. Observability for breaking changes is disabled by default.

To enable observability:

1. Enable the :ref:`enable_breaking_changes_observability
   <envoy_v3_api_field_config.bootstrap.v3.Bootstrap.enable_breaking_changes_observability>` flag in
   the :ref:`Bootstrap <envoy_v3_api_msg_config.bootstrap.v3.Bootstrap>` configuration:

   .. yamlinclude:: _include/runtime-breaking-changes.yaml
       :path: enable_breaking_changes_observability

2. Configure access logging to include the ``envoy.breaking_changes_tracker`` filter state using
   ``%FILTER_STATE(envoy.breaking_changes_tracker:PLAIN)%``:

   .. yamlinclude:: _include/runtime-breaking-changes.yaml
       :path:
          static_resources.listeners[name=listener_0]
          filter_chains[0]
          filters[name=envoy.filters.network.http_connection_manager]
          typed_config.access_log

When the :ref:`enable_breaking_changes_observability
<envoy_v3_api_field_config.bootstrap.v3.Bootstrap.enable_breaking_changes_observability>` flag in
:ref:`Bootstrap <envoy_v3_api_msg_config.bootstrap.v3.Bootstrap>` is enabled, breaking changes
encountered during request processing will be recorded in the ``envoy.breaking_changes_tracker``
filter state and included in the access log. If the flag is disabled, no breaking changes are
recorded in filter state.

.. _arch_overview_runtime_extensible_runtime:

Extensible runtime
------------------

Envoy's built-in ``Runtime::runtimeFeatureEnabled`` evaluates each runtime guard as a single
process-wide boolean flag. Extensible runtime allows replacing that lookup with a custom
``ExtensibleRuntime::Provider`` extension, enabling deployments to back runtime guards with their own
feature management or experimentation systems and incorporate connection or request context into flag
decisions.

Example use cases include:

* **Progressive rollouts**: Gradually enable a change across a fraction of traffic rather than
  toggling a flag on or off for the entire Envoy process at once.
* **Traffic targeting and client exemptions**: Enable a change only for specific traffic (such as a
  route, listener, or tenant), or exempt affected clients from a breaking change without disabling
  the flag across the entire proxy.
* **Live traffic testing**: Enable or disable a runtime guard on individual test connections or
  requests to verify a code path in production before rolling it out broadly.

To use extensible runtime:

1. Implement :repo:`ExtensibleRuntime::Provider <envoy/runtime/extensible_runtime.h>` and
   :repo:`ExtensibleRuntime::ProviderFactory <envoy/runtime/extensible_runtime.h>`, and register the
   factory under the ``envoy.extensible_runtime`` category:

   .. code-block:: cpp

      class MyProvider : public ExtensibleRuntime::Provider {
      public:
        bool runtimeFeatureEnabled(absl::string_view feature) const override {
          // Evaluate a feature without connection or request context.
        }

        bool connectionRuntimeFeatureEnabled(
            absl::string_view feature, const StreamInfo::StreamInfo& stream_info) const override {
          // Evaluate a connection-level feature using connection context from stream_info.
        }

        bool requestRuntimeFeatureEnabled(
            absl::string_view feature, const StreamInfo::StreamInfo& stream_info) const override {
          // Evaluate a request-level feature using request or connection context from stream_info.
        }
      };

      class MyProviderFactory : public ExtensibleRuntime::ProviderFactory {
      public:
        std::string name() const override { return "custom.extensible_runtime.my_provider"; }

        ProtobufTypes::MessagePtr createEmptyConfigProto() override {
          return std::make_unique<my_org::extensible_runtime::v3::MyProviderConfig>();
        }

        ExtensibleRuntime::ProviderPtr createProvider(const Protobuf::Message& config) override {
          return std::make_unique<MyProvider>(config);
        }
      };

      REGISTER_FACTORY(MyProviderFactory, ExtensibleRuntime::ProviderFactory);

2. Configure :ref:`extensible_runtime
   <envoy_v3_api_field_config.bootstrap.v3.LayeredRuntime.extensible_runtime>` in
   :ref:`LayeredRuntime <envoy_v3_api_msg_config.bootstrap.v3.LayeredRuntime>`:

   .. code-block:: yaml

      layered_runtime:
        extensible_runtime:
          name: custom.extensible_runtime.my_provider
          typed_config:
            "@type": type.googleapis.com/my_org.extensible_runtime.v3.MyProviderConfig

3. Query feature flags in code using :repo:`source/common/runtime/extensible_runtime.h`:

   .. code-block:: cpp

      // Without connection or request context:
      if (ExtensibleRuntime::runtimeFeatureEnabled("envoy.reloadable_features.my_feature")) {
        // ...
      }

      // Connection-level feature:
      if (ExtensibleRuntime::connectionRuntimeFeatureEnabled(
              "envoy.reloadable_features.my_conn_feature", connection.streamInfo())) {
        // ...
      }

      // Request-level feature:
      if (ExtensibleRuntime::requestRuntimeFeatureEnabled(
              "envoy.reloadable_features.my_req_feature", stream_info)) {
        // ...
      }

   When :ref:`extensible_runtime
   <envoy_v3_api_field_config.bootstrap.v3.LayeredRuntime.extensible_runtime>` is configured, these
   functions evaluate flags through the configured ``ExtensibleRuntime::Provider``; when unset, they
   fall back to ``Runtime::runtimeFeatureEnabled(feature)``.

   Because a provider's state can change during a connection or request, repeated calls with the
   same ``StreamInfo`` are not guaranteed to return the same value. As with
   ``Runtime::runtimeFeatureEnabled``, callers that need the same value across multiple calls should
   evaluate the feature once and store the result.

``ExtensibleRuntime::Provider`` also has two optional hooks. They let a provider give the same
answer for the whole connection or request: decide once in the hook, store the decision in the
``StreamInfo``, and return it from later evaluations.

* ``onConnectionAccepted`` is called when a downstream connection is accepted, before listener
  filters run.
* ``onRequestHeaders`` is called when the HTTP connection manager receives the headers of a
  downstream request, before it validates or modifies them or selects a route.

The hooks are called for downstream connections and downstream HTTP requests only. A request that
Envoy creates itself, such as a mirrored request, has its own ``StreamInfo``, which holds no stored
decision. A provider must handle this case.
