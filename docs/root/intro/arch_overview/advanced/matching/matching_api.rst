.. _arch_overview_matching_api:

Matching API
============

The :ref:`matching API <envoy_v3_api_msg_.xds.type.matcher.v3.Matcher>` selects an *action* from
the data of a connection, request or other input: for example a filter chain for a connection, a
route for a request, or whether to skip a filter.

A matcher can be a tree, which looks up a value in a map, rather than trying each rule in turn, so
it can match among many rules in less than linear time.

Where it is used
----------------

:ref:`Listeners <arch_overview_matching_listener>`
    Select a filter chain for each connection
    (:ref:`filter_chain_matcher <envoy_v3_api_field_config.listener.v3.Listener.filter_chain_matcher>`).
:ref:`Virtual hosts <arch_overview_sublinear_routing>`
    Select a route for each request
    (:ref:`matcher <envoy_v3_api_field_config.route.v3.VirtualHost.matcher>`).
:ref:`HTTP filters <arch_overview_matching_api_filters>`
    Skip a filter, or change what it does, for each request
    (:ref:`ExtensionWithMatcher <envoy_v3_api_msg_extensions.common.matching.v3.ExtensionWithMatcher>`,
    and the :ref:`composite filter <envoy_v3_api_msg_extensions.filters.http.composite.v3.Composite>`).
Clusters
    Select a transport socket for each upstream connection
    (:ref:`transport_socket_matcher <envoy_v3_api_field_config.cluster.v3.Cluster.transport_socket_matcher>`).
RBAC
    Allow or deny each request
    (:ref:`HTTP <envoy_v3_api_field_extensions.filters.http.rbac.v3.RBAC.matcher>`) or connection
    (:ref:`network <envoy_v3_api_field_extensions.filters.network.rbac.v3.RBAC.matcher>`).
UDP proxy
    Select a cluster for each session
    (:ref:`matcher <envoy_v3_api_field_extensions.filters.udp.udp_proxy.v3.UdpProxyConfig.matcher>`).
Other extensions
    Such as the :ref:`rate limit quota <envoy_v3_api_field_extensions.filters.http.rate_limit_quota.v3.RateLimitQuotaFilterConfig.bucket_matchers>`
    and :ref:`custom response <envoy_v3_api_field_extensions.filters.http.custom_response.v3.CustomResponse.custom_response_matcher>`
    filters, the :ref:`generic proxy <envoy_v3_api_field_extensions.filters.network.generic_proxy.v3.VirtualHost.routes>`,
    and the :ref:`stats access logger <envoy_v3_api_field_extensions.access_loggers.stats.v3.Config.Tag.rules>`.

Each says which inputs and actions it supports.

How a matcher works
-------------------

A matcher is one of:

:ref:`matcher_list <envoy_v3_api_field_.xds.type.matcher.v3.Matcher.matcher_list>`
    A list of predicates, tried in order. Each predicate is a single
    :ref:`input <envoy_v3_api_field_.xds.type.matcher.v3.Matcher.MatcherList.Predicate.SinglePredicate.input>`
    and how to match it, or ``and_matcher``, ``or_matcher`` or ``not_matcher`` of other predicates.
    The first that matches is used.
:ref:`matcher_tree <envoy_v3_api_field_.xds.type.matcher.v3.Matcher.matcher_tree>`
    A single input, looked up in a map:

    ``exact_match_map``
      A hash map, which matches in constant time.
    ``prefix_match_map``
      A trie, which matches the longest prefix.
    ``custom_match``
      An :ref:`extension <arch_overview_matching_api_matchers>`, such as an IP range trie.

What a match gives (:ref:`on_match <envoy_v3_api_msg_.xds.type.matcher.v3.Matcher.OnMatch>`) is
either an action, or another matcher, nested in the first.

If nothing in a matcher matches, its
:ref:`on_no_match <envoy_v3_api_field_.xds.type.matcher.v3.Matcher.on_no_match>` is used. If it has
none:

* A nested matcher goes back to its parent, which carries on as if it had not matched there: with the
  next predicate of a list, or the next less specific prefix, IP range or server name of a tree, and
  then with its own ``on_no_match``. So matching a predicate does not settle the result, unless it
  leads to an action. To keep the parent from carrying on, give the nested matcher an
  ``on_no_match``.
* The outermost matcher does not match, and what that means is up to what uses it: for example, a
  listener uses its default filter chain, and a filter wrapped in ``ExtensionWithMatcher`` runs as
  usual.

With :ref:`keep_matching <envoy_v3_api_field_.xds.type.matcher.v3.Matcher.OnMatch.keep_matching>`,
the action is taken, but matching carries on as if it had not matched. Only some uses support it:
others reject it.

If matching needs data that is not available yet, such as the response headers while the request is
being handled, it stops there, without trying the predicates that follow. When there is more data, it
starts again from the beginning: it does not carry on from where it stopped.

Inputs
------

An input gives the value to match. Which inputs can be used depends on what is being matched.

.. _extension_category_envoy.matching.http.input:

HTTP requests
^^^^^^^^^^^^^

* :ref:`Request headers <extension_envoy.matching.inputs.request_headers>`,
  :ref:`request trailers <extension_envoy.matching.inputs.request_trailers>`,
  :ref:`response headers <extension_envoy.matching.inputs.response_headers>` and
  :ref:`response trailers <extension_envoy.matching.inputs.response_trailers>`.
* :ref:`Query parameters <extension_envoy.matching.inputs.query_params>`.
* The :ref:`response status code <envoy_v3_api_msg_type.matcher.v3.HttpResponseStatusCodeMatchInput>`,
  or its :ref:`class <envoy_v3_api_msg_type.matcher.v3.HttpResponseStatusCodeClassMatchInput>`
  (such as ``5xx``).
* Whether the response is a :ref:`local reply <extension_envoy.matching.inputs.local_reply>`.
* :ref:`Dynamic metadata <extension_envoy.matching.inputs.dynamic_metadata>`, for the
  :ref:`metadata matcher <extension_envoy.matching.matchers.metadata_matcher>`. Other matchers are
  not rejected with this input, but get no value from it.
* :ref:`CEL attributes <extension_envoy.matching.inputs.cel_data_input>`, for the
  :ref:`CEL matcher <extension_envoy.matching.matchers.cel_matcher>`.
* :ref:`Dynamic module data <envoy_v3_api_msg_extensions.matching.http.dynamic_modules.v3.HttpDynamicModuleMatchInput>`,
  for the :ref:`dynamic modules matcher <extension_envoy.matching.matchers.dynamic_modules>`, which
  only takes this input.
* A :ref:`value from a dynamic module <envoy_v3_api_msg_extensions.matching.http.dynamic_modules.v3.DynamicModuleDataInput>`:
  a string that your code gives, from the request and response, for any matcher that takes a string,
  such as an ``exact_match_map``.
* The :ref:`network <extension_category_envoy.matching.network.input>` and
  :ref:`TLS <extension_category_envoy.matching.ssl.input>` inputs of the connection, except the
  transport and application protocols.

.. _extension_category_envoy.matching.network.input:

Connections
^^^^^^^^^^^

.. list-table::
  :header-rows: 1

  * - Input
    - TCP
    - UDP
    - HTTP
  * - :ref:`Destination IP <extension_envoy.matching.inputs.destination_ip>`
    - Yes
    - Yes
    - Yes
  * - :ref:`Destination port <extension_envoy.matching.inputs.destination_port>`
    - Yes
    - Yes
    - Yes
  * - :ref:`Source IP <extension_envoy.matching.inputs.source_ip>`
    - Yes
    - Yes
    - Yes
  * - :ref:`Source port <extension_envoy.matching.inputs.source_port>`
    - Yes
    - Yes
    - Yes
  * - :ref:`Network namespace <extension_envoy.matching.inputs.network_namespace>`
    - Yes
    - Yes
    - Yes
  * - :ref:`Direct source IP <extension_envoy.matching.inputs.direct_source_ip>`
    - Yes
    - No
    - Yes
  * - :ref:`Source type <extension_envoy.matching.inputs.source_type>`
    - Yes
    - No
    - Yes
  * - :ref:`Server name <extension_envoy.matching.inputs.server_name>`
    - Yes
    - No
    - Yes
  * - :ref:`Filter state <extension_envoy.matching.inputs.filter_state>`
    - Yes
    - No
    - Yes
  * - :ref:`Transport protocol <extension_envoy.matching.inputs.transport_protocol>`
    - Yes
    - No
    - No
  * - :ref:`Application protocol <extension_envoy.matching.inputs.application_protocol>`
    - Yes
    - No
    - No

.. _extension_category_envoy.matching.ssl.input:

TLS
^^^

From the peer certificate of a TCP connection or HTTP request:

* :ref:`URI SAN <extension_envoy.matching.inputs.uri_san>`.
* :ref:`DNS SAN <extension_envoy.matching.inputs.dns_san>`.
* :ref:`Subject <extension_envoy.matching.inputs.subject>`.

.. _extension_category_envoy.matching.transport_socket.input:

Upstream transport sockets
^^^^^^^^^^^^^^^^^^^^^^^^^^

For a cluster's
:ref:`transport_socket_matcher <envoy_v3_api_field_config.cluster.v3.Cluster.transport_socket_matcher>`:

.. _extension_envoy.matching.inputs.endpoint_metadata:

* Endpoint metadata (``EndpointMetadataInput``):
  from the selected endpoint.

.. _extension_envoy.matching.inputs.locality_metadata:

* Locality metadata (``LocalityMetadataInput``):
  from the selected endpoint's locality.

.. _extension_envoy.matching.inputs.transport_socket_filter_state:

* Filter state (``FilterStateInput``):
  from the downstream connection, where it is shared with the upstream connection, so that the
  transport socket can depend on the downstream connection.

Anywhere
^^^^^^^^

* An :ref:`environment variable <extension_envoy.matching.common_inputs.environment_variable>`.

.. _arch_overview_matching_api_matchers:

Matchers
--------

A predicate of a list matches its input with a
:ref:`string matcher <envoy_v3_api_msg_.xds.type.matcher.v3.StringMatcher>` (exact, prefix,
suffix, contains or regex), or with an
:ref:`input matcher <envoy_v3_api_field_.xds.type.matcher.v3.Matcher.MatcherList.Predicate.SinglePredicate.custom_match>`:

* :ref:`CEL <extension_envoy.matching.matchers.cel_matcher>`: a
  `Common Expression Language <https://github.com/google/cel-spec>`_ expression of
  :ref:`CEL attributes <extension_envoy.matching.inputs.cel_data_input>`.
* :ref:`IP <extension_envoy.matching.matchers.ip>`: whether an address is in a list of CIDR ranges.
* :ref:`Metadata <extension_envoy.matching.matchers.metadata_matcher>`: a value from the
  :ref:`dynamic metadata <extension_envoy.matching.inputs.dynamic_metadata>` input.
* :ref:`Runtime fraction <extension_envoy.matching.matchers.runtime_fraction>`: a fraction of
  inputs, by a hash of the input.
* :ref:`Consistent hashing <extension_envoy.matching.matchers.consistent_hashing>`: whether a hash
  of the input, modulo a number, is at least a threshold.
* :ref:`URI template <envoy_v3_api_msg_extensions.matching.input_matchers.uri_template.v3.UriTemplate>`:
  a path template, such as ``/api/{version}/items/{id}``.
* :ref:`Hyperscan <envoy_v3_api_msg_extensions.matching.input_matchers.hyperscan.v3alpha.Hyperscan>`:
  regular expressions, with Hyperscan (contrib only).
* :ref:`Dynamic modules <extension_envoy.matching.matchers.dynamic_modules>`: your own code, with
  the dynamic module data input.

For example, this predicate matches request paths with a URI template:

.. validated-code-block:: yaml
  :type-name: envoy.config.common.matcher.v3.Matcher.MatcherList.Predicate.SinglePredicate

  input:
    name: envoy.matching.inputs.request_headers
    typed_config:
      "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
      header_name: ":path"
  custom_match:
    name: envoy.matching.matchers.uri_template
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.matching.input_matchers.uri_template.v3.UriTemplate
      path_template: "/api/{version}/items/{id}"

A tree can look its input up with a custom matcher:

.. _extension_envoy.matching.custom_matchers.ip_range_matcher:

* :ref:`IP ranges <envoy_v3_api_msg_.xds.type.matcher.v3.IPMatcher>`: CIDR ranges, which can
  overlap, in a trie.

.. _extension_envoy.matching.custom_matchers.domain_matcher:

* :ref:`Server names <envoy_v3_api_msg_.xds.type.matcher.v3.ServerNameMatcher>`: exact and wildcard
  domain names, tried from the most specific, so ``www.example.com``, then ``*.example.com``, then
  ``*.com``, then ``*``. Not supported for UDP.

.. _extension_envoy.matching.inputs.cel_data_input:

.. _extension_envoy.matching.matchers.cel_matcher:

The CEL matcher uses the
:ref:`CEL data input <envoy_v3_api_msg_.xds.type.matcher.v3.HttpAttributesCelMatchInput>` and the
:ref:`CEL input matcher <envoy_v3_api_msg_.xds.type.matcher.v3.CelMatcher>` together.

.. _extension_category_envoy.matching.action:

Actions
-------

What an action is depends on what uses the matcher: a filter chain name for a listener, a route
for a virtual host, and so on. Each use says which actions it supports. Some actions are
extensions:

.. _extension_envoy.matching.actions.format_string:

* :ref:`Format string <envoy_v3_api_msg_config.core.v3.SubstitutionFormatString>`: for listeners,
  gives the name of the filter chain from the connection's dynamic metadata or filter state. For
  example:

  .. validated-code-block:: yaml
    :type-name: envoy.config.common.matcher.v3.Matcher.OnMatch

    action:
      name: foo
      typed_config:
        "@type": type.googleapis.com/envoy.config.core.v3.SubstitutionFormatString
        text_format_source:
          inline_string: "%DYNAMIC_METADATA(com.test_filter:test_key)%"

.. _extension_envoy.matching.action.transport_socket.name:

* Transport socket name (``TransportSocketNameAction``):
  for clusters, selects one of the cluster's named transport sockets.
* :ref:`Transform stat <envoy_v3_api_msg_extensions.matching.actions.transform_stat.v3.TransformStat>`:
  for the stats access logger, drops a stat, or drops or changes a tag.

.. _arch_overview_matching_api_filters:

HTTP filters
------------

An HTTP filter, downstream or upstream, can be wrapped in an
:ref:`ExtensionWithMatcher <envoy_v3_api_msg_extensions.common.matching.v3.ExtensionWithMatcher>`,
with a matcher that is evaluated for each request, as its data arrives. Routes can override the
matcher, with
:ref:`ExtensionWithMatcherPerRoute <envoy_v3_api_msg_extensions.common.matching.v3.ExtensionWithMatcherPerRoute>`.

If the matcher gives the
:ref:`SkipFilter <envoy_v3_api_msg_extensions.filters.common.matcher.action.v3.SkipFilter>`
action, the filter is skipped for the rest of the request. Other actions are passed to the filter.
If it does not match, the filter runs as usual.

For example, this skips the :ref:`fault filter <envoy_v3_api_msg_extensions.filters.http.fault.v3.HTTPFault>`
for requests with the header ``some-header: some_value_to_match_on``:

.. yamlinclude:: _include/simple.yaml
    :path:
       static_resources.listeners[0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=with-matcher]

A tree can be combined with lists, in any order: a tree is fast, but only matches one input, and
a list can match several. For example, this skips the filter for requests with
``some-header: some_value_to_match_on``, and ``second-header`` set to ``foo`` or ``bar``:

.. yamlinclude:: _include/complicated.yaml
    :path:
       static_resources.listeners[0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=with-matcher]

.. _arch_overview_matching_api_iteration_impact:

Matching on data after the request headers
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Matching on the request headers is simplest: the match is made before the filter sees anything.

A matcher can use later data, such as the response headers or trailers, but the filter is not
stopped while it waits for them: it sees the request as usual until the match is made. So a filter
that is skipped on later data has already done part of its work.

For example, if the gRPC-Web filter is skipped on the response headers, it has already turned the
gRPC-Web request into a gRPC request, but does not turn the response back into gRPC-Web, so the
client gets a response it cannot read. If it is skipped on the response trailers, it has already
sent the response body, but does not write the trailers as a gRPC-Web trailer frame, so the client
gets no gRPC status.

A filter that has to know the match before it acts has to stop iteration itself.

Validation
^^^^^^^^^^

A filter can limit which inputs its matcher can use, to avoid the problems above. It can allow the
inputs whose data is available by a given point, plus a list of other inputs. The route table, for
instance, allows any input available once the request headers arrive, such as the connection,
request header and query parameter inputs. A matcher that uses other inputs is rejected when the
configuration is loaded, with the input that is not allowed. The filters' docs say if they limit the
inputs.

For example, this matcher could not be used with a filter that only allows
:ref:`HttpRequestHeaderMatchInput <envoy_v3_api_msg_type.matcher.v3.HttpRequestHeaderMatchInput>`,
as it also matches on a response header:

.. yamlinclude:: _include/request_response.yaml
    :path:
       static_resources.listeners[0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=with-matcher]

.. _arch_overview_sublinear_routing:

Routing
-------

A :ref:`virtual host <envoy_v3_api_msg_config.route.v3.VirtualHost>` can select routes with a
:ref:`matcher <envoy_v3_api_field_config.route.v3.VirtualHost.matcher>`, instead of its list of
routes, with a :ref:`Route <envoy_v3_api_msg_config.route.v3.Route>` or
:ref:`RouteList <envoy_v3_api_msg_config.route.v3.RouteList>` as the action. See
:ref:`the examples <arch_overview_http_routing_matcher>`.

A list of routes is tried in order, so the time to match grows with the number of routes, which
can matter with thousands of them. A tree matches in less than linear time:

``prefix_match_map``
  A trie, which matches the longest prefix, in time that grows with the length of the input, not
  the number of routes. Each character is matched exactly: there are no wildcards.
``exact_match_map``
  A hash map, which matches exactly, in constant time.

Trees can be nested, and mixed with lists.

Example 1: one trie of paths
^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Requests are routed to clusters by the prefix of their path:

.. image:: /_static/sublinear_routing_img1.png

A request for ``/new_endpoint/path/2/abc`` is routed to ``cluster_2``. This makes one trie of the
paths, with one lookup for each request. With ``exact_match_map`` instead of ``prefix_match_map``,
it would be a hash map, and the path would have to match exactly.

.. yamlinclude:: /_configs/route/sublinear_routing_example1.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.http_connection_manager]
       typed_config.route_config.virtual_hosts[name=local_service]
       matcher.matcher_tree

Example 2: nested tries of several headers
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Three tries, of the path, ``x-foo-header`` and ``x-bar-header``, nested. (With ``exact_match_map``,
they would be hash maps.)

.. image:: /_static/sublinear_routing_img2.png

A request for ``/new_endpoint/path/2/video``, with ``x-foo-header: foo-2`` and
``x-bar-header: bar-2``, is looked up in tries A, B and C in turn.

.. yamlinclude:: /_configs/route/sublinear_routing_example2.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.http_connection_manager]
       typed_config.route_config.virtual_hosts[name=local_service]
       matcher.matcher_tree

Example 3: a trie and a list
^^^^^^^^^^^^^^^^^^^^^^^^^^^^

A trie, mixed with a list of routes matched in order.

.. image:: /_static/sublinear_routing_img3.png

.. yamlinclude:: /_configs/route/sublinear_routing_example3.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.http_connection_manager]
       typed_config.route_config.virtual_hosts[name=local_service]
       matcher.matcher_tree

Example 4: exact matches, then prefixes
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

A hash map of exact paths, and if none matches, a trie of prefixes.

.. yamlinclude:: /_configs/route/sublinear_routing_example4.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.http_connection_manager]
       typed_config.route_config.virtual_hosts[name=local_service]
       matcher
