.. _config_http_filters_golang:

Golang
======

The HTTP Golang filter allows `Golang <https://go.dev/>`_ to be run during both the request
and response flows and makes it easier to extend Envoy.

Go plugins used by this filter can be recompiled independently of Envoy.

See the `Envoy's Golang extension proposal documentation
<https://docs.google.com/document/d/1noApyS0IfmOGmEOHdWk2-BOp0V37zgXMM4MdByr1lQk/edit?usp=sharing>`_
for more details on the filter's implementation.

Developing a Go plugin
----------------------

Envoy's Go plugins must implement the :repo:`StreamFilter API <contrib/golang/common/go/api/filter.go>`.

.. attention::
  The Go plugin API is not yet stable, you are **strongly** recommended to use the same version of Go plugin SDK and Envoy.

When you are using a release version of Envoy, i.e. 1.26.x,
you should use ``github.com/envoyproxy/envoy v1.26.x`` in the go.mod file.

When you are not using a release, i.e. the latest main branch of Envoy,
you could use ``go get -u github.com/envoyproxy/envoy@SHA`` to get the same version of Go plugin SDK,
the SHA is the latest commit sha.

Building a Go plugin
--------------------

.. attention::
  When building a Go plugin dynamic library, you **must** use a Go version consistent
  with Envoy's version of glibc.

One way to ensure a compatible Go version is to use the Go binary provided by Envoy's bazel setup:

.. code-block:: console

   $ bazel run @go_sdk//:bin/go -- version
   ...
   go version goX.YZ linux/amd64

For example, to build the ``.so`` for a ``foo`` plugin, you might run:

.. code-block:: console

   $ bazel run @go_sdk//:bin/go build -- --buildmode=c-shared  -v -o path/to/output/libfoo.so path/to/src/foo

Configuration
-------------

.. tip::
   This filter should be configured with the type URL
   :ref:`type.googleapis.com/envoy.extensions.filters.http.golang.v3alpha.Config <envoy_v3_api_msg_extensions.filters.http.golang.v3alpha.Config>`.

A prebuilt Golang HTTP filter  ``my_plugin.so`` might be configured as follows:

.. yamlinclude:: /_configs/go/golang.yaml
   :path:
      static_resources.listeners[name=listener_0]
      filter_chains[0]
      filters[name=envoy.filters.network.http_connection_manager]
      typed_config.http_filters[0]

An :ref:`HttpConnectionManager
<envoy_v3_api_msg_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager>` can
have multiple Go plugins in its :ref:`http_filters
<envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.http_filters>`:

.. yamlinclude:: /_configs/go/golang.yaml
   :path:
      static_resources.listeners[name=listener_0]
      filter_chains[0]
      filters[name=envoy.filters.network.http_connection_manager]
      typed_config.http_filters
   :emphasize:
      [0]
      [2]

This can be useful if, for example, you have one plugin that provides authentication, and another
that provides connection limiting.

Extensible plugin configuration
-------------------------------

Envoy's Go plugins can specify and use their own configuration.

Below is a very simple example of how such a plugin might be configured in Envoy:

.. yamlinclude:: /_configs/go/golang-with-config.yaml
   :path:
      static_resources.listeners[name=listener_0]
      filter_chains[0]
      filters[name=envoy.filters.network.http_connection_manager]
      typed_config.http_filters[name=envoy.filters.http.golang]
      typed_config.plugin_config

See the :repo:`StreamFilter API <contrib/golang/common/go/api/filter.go>`
for more information about how the plugin's configuration data can be accessed.

Per-route plugin configuration
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Go plugins can be configured on a
:ref:`per-route <envoy_v3_api_field_config.route.v3.Route.typed_per_filter_config>` basis, as in the example below:

.. yamlinclude:: /_configs/go/golang-with-per-route-config.yaml
   :path:
      static_resources.listeners[name=listener_0]
      filter_chains[0]
      filters[name=envoy.filters.network.http_connection_manager]
      typed_config
   :emphasize:
      http_filters[name=envoy.filters.http.golang]
      route_config.typed_per_filter_config

Per-virtualhost plugin configuration
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Go plugins can also be configured on a
:ref:`per-virtualhost <envoy_v3_api_field_config.route.v3.VirtualHost.typed_per_filter_config>`  basis:

.. yamlinclude:: /_configs/go/golang-with-per-virtualhost-config.yaml
   :path:
      static_resources.listeners[name=listener_0]
      filter_chains[0]
      filters[name=envoy.filters.network.http_connection_manager]
      typed_config
   :emphasize:
      http_filters[name=envoy.filters.http.golang]
      route_config.virtual_hosts[name=service_0]
         routes[0]
         typed_per_filter_config

Panic handling
--------------

A panic in a Go plugin is recovered in the plugin's callbacks, and in goroutines that call
``RecoverPanic()``. By default the filter then ends the stream with a ``500`` local reply.

With :ref:`panic_policy <envoy_v3_api_field_extensions.filters.http.golang.v3alpha.Config.panic_policy>`
set to ``CONTINUE``, the stream continues instead, as if the plugin had returned ``Continue``, and the
plugin is not called again for that stream. Header and body changes made before the panic are kept.
This suits a plugin whose work is optional, such as one that only adds headers, where letting the
request through is better than failing it.

A panic in a goroutine that does not call ``RecoverPanic()`` still crashes Envoy, whatever the policy.

Memory limit
------------

Each Go library runs its own Go runtime inside the Envoy process. Its memory is Envoy's memory, so a
plugin that uses too much can get the whole process killed for running out of memory.

:ref:`library_memory_limit_bytes <envoy_v3_api_field_extensions.filters.http.golang.v3alpha.Config.library_memory_limit_bytes>`
sets a soft memory limit on the Go runtime of the library. Near the limit, the Go garbage collector
runs more often and returns freed memory to the system sooner, which keeps garbage from piling up.
It does not cap memory that the plugin still references, and the extra collections cost CPU, so set
it well above the normal memory use of the library and keep alerting on Envoy's memory.

The limit lasts as long as the config that set it. Filter configs that load the same library file
share one Go runtime, even with different ``library_id`` values, and the newest of them that sets
the field decides the limit. So a rejected config update leaves the limit as it was, and once no
config sets the field, the Go runtime gets back the limit it had before.

A library built with a Go SDK that does not support the field loads without a limit, and the
``memory_limit_unsupported`` counter is incremented.

.. _config_http_filters_golang_stats:

Statistics
----------

The Golang filter outputs statistics in the ``http.<stat_prefix>.golang.`` namespace. The
:ref:`stat prefix <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.stat_prefix>`
comes from the owning HTTP connection manager.

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  memory_limit_unsupported, Counter, Filter configs that set ``library_memory_limit_bytes`` for a library whose Go SDK does not support it.
  panic_error, Counter, Total recovered panics in Go plugins.
  panic_continued, Counter, Recovered panics that continued the stream because ``panic_policy`` is ``CONTINUE``.

Complete example
----------------

Learn more about building and running a plugin for the Envoy Go filter in the step by step :ref:`Envoy Go Sandbox <install_sandboxes_golang_http>`.
