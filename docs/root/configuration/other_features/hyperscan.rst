.. _config_hyperscan:

Hyperscan
=========

* :ref:`Matcher v3 API reference <envoy_v3_api_msg_extensions.matching.input_matchers.hyperscan.v3alpha.Hyperscan>`
* :ref:`Regex engine v3 API reference <envoy_v3_api_msg_extensions.regex_engines.hyperscan.v3alpha.Hyperscan>`

`Hyperscan <https://github.com/intel/hyperscan>`_ is a high-performance multiple regex matching library, which uses
hybrid automata techniques to allow simultaneous matching of large numbers of regular expressions and for the matching
of regular expressions across streams of data. Hyperscan supports the `pattern syntax
<https://intel.github.io/hyperscan/dev-reference/compilation.html#pattern-support>`_ used by PCRE.

Hyperscan is only valid in the :ref:`contrib image <install_contrib>`.

Hyperscan can be used as a matcher of :ref:`generic matching <arch_overview_generic_matching>`, or enabled as a regex
engine globally.

As a matcher of generic matching
--------------------------------

Generic matching has been implemented in a few of components and extensions in Envoy, including
:ref:`filter chain matcher <envoy_v3_api_field_config.listener.v3.Listener.filter_chain_matcher>`, :ref:`route matcher
<envoy_v3_api_field_config.route.v3.VirtualHost.matcher>` and :ref:`RBAC matcher
<envoy_v3_api_field_extensions.filters.http.rbac.v3.RBAC.matcher>`. Hyperscan matcher can be used in generic matcher as
a custom matcher in the following structure:

.. yamlinclude:: _include/hyperscan_matcher.yaml
    :path:
       static_resources.listeners[0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.route_config.virtual_hosts[name=app]
       matcher.matcher_list.matchers[0]
       predicate.single_predicate.custom_match

The behavior of regex matching in Hyperscan matchers can be configured, please refer to the :ref:`API reference
<envoy_v3_api_msg_extensions.matching.input_matchers.hyperscan.v3alpha.Hyperscan.Regex>`.

Hyperscan matcher also supports multiple pattern matching which allows matches to be reported for several patterns
simultaneously. Multiple pattern matching can be turned on in the following structure:

.. yamlinclude:: _include/hyperscan_matcher_multiple.yaml
    :path:
       static_resources.listeners[0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.route_config.virtual_hosts[name=app]
       matcher.matcher_list.matchers[0]
       predicate.single_predicate.custom_match
    :emphasize: typed_config.regexes

As a regex engine
-----------------

Hyperscan regex engine acts in the similar behavior with the default regex engine Google RE2 like it turns on UTF-8
support by default. Hyperscan regex engine can be easily configured with the following configuration.

.. yamlinclude:: _include/hyperscan_regex_engine.yaml
    :path: default_regex_engine
