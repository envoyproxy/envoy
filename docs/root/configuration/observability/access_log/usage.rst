.. _config_access_log:

Access logging
==============

See the :ref:`architecture overview <arch_overview_access_logs>` for where access logs can be
configured, when entries are written, filters and sinks.

Configuration
-------------

Each :ref:`access log <envoy_v3_api_msg_config.accesslog.v3.AccessLog>` has a sink, in its
``typed_config``, and optionally a ``filter``. For example, an HTTP connection manager that logs
each request to stdout, as JSON:

.. yamlinclude:: _include/json-format-config.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.access_log

.. _config_access_log_format:

Formats
-------

The file, stdout and stderr sinks write each entry in the format of their ``log_format``
(a :ref:`SubstitutionFormatString <envoy_v3_api_msg_config.core.v3.SubstitutionFormatString>`):

:ref:`text_format_source <envoy_v3_api_field_config.core.v3.SubstitutionFormatString.text_format_source>`
    A :ref:`format string <config_access_log_format_strings>`, for plain text.
:ref:`json_format <envoy_v3_api_field_config.core.v3.SubstitutionFormatString.json_format>`
    A :ref:`format dictionary <config_access_log_format_dictionaries>`, for JSON.

Without a format (``log_format``, or the file sink's deprecated fields), they use the
:ref:`default format <config_access_log_default_format>`.

Both are made of :ref:`command operators <config_access_log_command_operators>`, such as
``%RESPONSE_CODE%``, which Envoy replaces with values for each entry.

.. attention::

  The :ref:`file sink <envoy_v3_api_msg_extensions.access_loggers.file.v3.FileAccessLog>`'s own
  top-level ``format``, ``json_format`` and ``typed_json_format`` fields are deprecated: use
  ``log_format``.

.. _config_access_log_format_strings:

Format strings
^^^^^^^^^^^^^^

A format string is text, with command operators. Envoy does not add a newline, so end the string
with one.

.. _config_access_log_default_format:

Default format
^^^^^^^^^^^^^^

Without a format, Envoy uses this format string:

.. code-block:: none

  [%START_TIME%] "%REQUEST_HEADER(:METHOD)% %REQUEST_HEADER(X-ENVOY-ORIGINAL-PATH?:PATH)% %PROTOCOL%"
  %RESPONSE_CODE% %RESPONSE_FLAGS% %BYTES_RECEIVED% %BYTES_SENT% %DURATION%
  %RESPONSE_HEADER(X-ENVOY-UPSTREAM-SERVICE-TIME)% "%REQUEST_HEADER(X-FORWARDED-FOR)%" "%REQUEST_HEADER(USER-AGENT)%"
  "%REQUEST_HEADER(X-REQUEST-ID)%" "%REQUEST_HEADER(:AUTHORITY)%" "%UPSTREAM_HOST%"

For example:

.. code-block:: console

  [2016-04-15T20:17:00.310Z] "POST /api/v1/locations HTTP/2" 204 - 154 0 226 100 "10.0.35.28"
  "nsq2http" "cc21d9b0-cf5c-432b-8c7e-98aeb7988cd2" "locations" "tcp://10.0.2.1:80"

.. _config_access_log_format_dictionaries:

Format dictionaries
^^^^^^^^^^^^^^^^^^^

A format dictionary maps keys to values, for structured output, such as JSON. A value can be a
string of text, command operators, or both, or a number, a boolean, a list, or a nested dictionary.

With the ``json_format`` of the example above, each entry is written as:

.. code-block:: json

  {"duration":123,"my_custom_header":"value_of_MY_CUSTOM_HEADER","protocol":"HTTP/1.1"}

Envoy writes each entry on one line, with the keys sorted and no whitespace, and adds the newline
itself.

Values have types: a command operator gives a number, a boolean, an object or a list where it has
one. This only applies where the operator is the whole value: ``"%DURATION%"`` gives a number, but
``"%DURATION%.0"`` gives a string.

.. note::

  Envoy writes integers exactly, but JSON parsers that read numbers as floating point lose
  precision for integers greater than :math:`2^{53}`.

.. _config_access_log_command_operators:

Command operators
-----------------

Command operators are replaced with values for each entry. Most access logs, such as HTTP and TCP,
share the same operators, though some give different values for each, as their descriptions say.

Some components have their own. The :ref:`DNS filter <envoy_v3_api_field_extensions.filters.udp.dns_filter.v3.DnsFilterConfig.access_log>`
currently accepts only its own operators (such as ``%QUERY_NAME%``), and rejects a format with any
other.

Where a value is not set, Envoy writes ``-``, in text and within a longer JSON string (so
``"header=%REQUEST_HEADER(missing)%"`` gives ``"header=-"``). Where the operator is the whole JSON
value, it writes ``null``.

With :ref:`omit_empty_values <envoy_v3_api_field_config.core.v3.SubstitutionFormatString.omit_empty_values>`,
Envoy writes nothing instead of ``-``, and leaves out JSON keys whose whole value is not set.

Values that are set but empty, such as an empty header, are ``""`` in JSON.

Values are strings unless the operator's description says otherwise.

See the :ref:`command operators <config_advanced_substitution_operators>`.
