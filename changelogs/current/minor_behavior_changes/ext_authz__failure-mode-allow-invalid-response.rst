The ext_authz filter now honors ``failure_mode_allow`` for invalid responses from the
authorization service (for example, disallowed header mutations), in addition to communication
failures and HTTP 5xx errors. Previously such invalid responses were always rejected with a 500,
even when ``failure_mode_allow`` was set to ``true``.
