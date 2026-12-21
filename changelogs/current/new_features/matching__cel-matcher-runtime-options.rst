The ``envoy.matching.matchers.cel_matcher`` input matcher now also accepts
:ref:`CelMatcher <envoy_v3_api_msg_extensions.matching.input_matchers.cel.v3.CelMatcher>`. It has
the same fields as ``xds.type.matcher.v3.CelMatcher``, and also lets you set the CEL runtime
options for the expression with :ref:`cel_config
<envoy_v3_api_field_extensions.matching.input_matchers.cel.v3.CelMatcher.cel_config>`, for example
to allow string concatenation or the string extension functions in matcher expressions. To move
from ``xds.type.matcher.v3.CelMatcher``, change the type URL and keep the same field values.
