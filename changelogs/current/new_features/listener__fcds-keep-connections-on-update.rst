Added the ``update_mode`` field to the Filter Chain Discovery Service (FCDS) configuration of a
listener. With ``KEEP_CONNECTIONS``, an update of a filter chain no longer drains the connections
that use it. They remain open on the previous version of the filter chain, and only new connections
use the new version. The removal of the filter chain still drains the connections of all of its
versions. The default mode keeps the existing behavior of draining the connections on an update.
